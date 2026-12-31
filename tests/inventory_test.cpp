// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "sleep.h"
#include <KPluginMetaData>
#include <KQuickConfigModule>
#include <KQuickConfigModuleLoader>
#include <QAccessible>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlComponent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <filesystem>
#include <unistd.h>

class Fixture : public Probe
{
public:
    Evidence data;
    QMap<QString, Mapping> mappings;
    Evidence collect() const override { return data; }
    Mapping mapFile(const QString &path) const override { return mappings.value(path); }
};

static QStringList labels(QQuickItem *item)
{
    QStringList result;
    if (item->isVisible() && item->property("textFormat").isValid()) {
        const auto text = item->property("text").toString();
        if (!text.isEmpty())
            result << text;
    }
    for (auto child : item->childItems())
        result << labels(child);
    return result;
}

static QString field(const QStringList &page, const QString &title, const QString &key)
{
    for (int i = 0; i < page.size(); ++i) {
        if (page[i] == title && page.value(i - 1) == "Swap area") {
            const auto row = page.indexOf(key, i + 1);
            if (row > i && row < page.indexOf("Hibernation support", i + 1))
                return page.value(row + 1);
        }
        if (page[i] != title || page.value(i + 1) != "Type")
            continue;
        for (int j = i + 1; j < page.size() && page.value(j + 1) != "Type"; ++j)
            if (page[j] == key)
                return page.value(j + 1);
    }
    return {};
}

class InventoryTest : public QObject
{
    Q_OBJECT
    Fixture source;
    KQuickConfigModule *vm, *hib, *disk, *tpm;
    QStringList memory, sleep, volumes, hardware;

    QList<QQuickItem *> cards(QQuickItem *item, const QString &name = "encryptedVolume")
    {
        QList<QQuickItem *> found;
        if (item->objectName() == name)
            found << item;
        for (auto child : item->childItems())
            found << cards(child, name);
        return found;
    }

    void refresh(bool expand = true, KQuickConfigModule *module = nullptr)
    {
        QSignalSpy changed(&Inventory::instance(), &Inventory::changed);
        QVERIFY(QMetaObject::invokeMethod(module ? module : hib, "refresh"));
        QTRY_VERIFY_WITH_TIMEOUT(changed.count() >= 2 && !Inventory::instance().busy(), 5000);
        if (expand)
            for (auto *module : {vm, hib})
                for (auto *card : cards(module->mainUi(), "systemDetails"))
                    card->setProperty("expanded", true);
        memory = labels(vm->mainUi());
        sleep = labels(hib->mainUi());
        if (expand)
            for (auto *card : cards(disk->mainUi()))
                card->setProperty("expanded", true);
        volumes = labels(disk->mainUi());
        hardware = labels(tpm->mainUi());
        QVERIFY2(memory.contains("Memory overview"), qPrintable(memory.join('|')));
        QVERIFY(sleep.contains("Resume target"));
        QVERIFY(!(memory + sleep + volumes + hardware).join(' ').contains("SENTINEL"));
    }

    bool resumeUnknown() const
    {
        const auto index = sleep.indexOf("Resume target");
        return index >= 0 && sleep.mid(index, sleep.indexOf("Hibernation support") - index).contains("Unknown");
    }

    void fileSwap()
    {
        source.data.swaps.text += "/swap\\040file file 2048 1024 -2\n";
        source.mappings["/swap file"] = {"/dev/vda1", "ext4", {"1048576", {}}, 16384};
        source.data.commandLine.text += " resume=UUID=root-id resume_offset=32";
    }

private Q_SLOTS:
    void initTestCase()
    {
        Inventory::instance(&source);
        for (auto pair : {qMakePair("virtualmemory", &vm), qMakePair("hibernation", &hib),
                          qMakePair("diskencryption", &disk), qMakePair("tpm", &tpm)}) {
            auto metadata = KPluginMetaData::findPluginById("plasma/kcms/systemsettings", "kcm_" + QString(pair.first));
            QVERIFY(metadata.isValid());
            auto result = KQuickConfigModuleLoader::loadModule(metadata, this);
            QVERIFY2(result.plugin, qPrintable(result.errorText));
            auto module = result.plugin;
            *pair.second = module;
            QVERIFY(module->mainUi());
            QCOMPARE(bool(module->buttons()), module == vm || module == hib);
            QVERIFY(!module->needsSave());
        }
        QTRY_VERIFY(!Inventory::instance().pages.isEmpty());
    }

    void init()
    {
        source.mappings.clear();
        source.data = {};
        QFile blocks("fixtures/blocks.json");
        QVERIFY(blocks.open(QIODevice::ReadOnly));
        auto &e = source.data;
        e.blocks.text = blocks.readAll();
        e.memory.text = "MemTotal: 8192 kB\nMemAvailable: 4096 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB";
        e.commandLine.text = "quiet password=SENTINEL";
        e.swaps.text = "Filename Type Size Used Priority\n";
        e.resume.text = "0:0";
        e.offset.text = "0";
        e.states.text = "freeze mem disk";
        e.sleepModes = {"platform", "shutdown"};
        e.logind.text = "challenge";
        e.crypttab.text = "safe UUID=luks-id /keys/SENTINEL luks";
    }

    void sleepSecurity()
    {
        auto &e = source.data;
        auto availability = [&](const QString &expected) {
            refresh(false);
            const auto start = sleep.indexOf("Hibernation support");
            QVERIFY(start >= 0 && !sleep.contains("logind CanHibernate"));
            QCOMPARE(sleep.value(start + 1), "Availability");
            QCOMPARE(sleep.value(start + 2), expected);
        };
        const auto empty = e.swaps.text;
        e.logind.text = "yes";
        availability("Unavailable");
        e.swaps.text = empty + "/dev/zram0 partition 8192 0 10\n";
        availability("Unavailable");
        e.swaps.text = empty + "/missing file 8192 0 10\n";
        availability("Unknown");
        e.swaps.text = empty + "/dev/mapper/vg-swap partition 8192 0 10\n";
        availability("Available");
        const auto keys = e.crypttab;
        e.crypttab = {{}, "Permission denied"};
        availability("Unknown");
        e.swaps.text += "/dev/vda2 partition 8192 0 8\n";
        availability("Available");
        e.crypttab = keys;
        e.swaps.text = empty + "/dev/vda2 partition 8192 0 10\n";
        availability("Available");
        for (const auto &answer : {"no", "na", "inhibited"}) {
            e.logind.text = answer;
            availability("Unavailable");
        }
        e.logind = {{}, "Cannot contact systemd-logind"};
        availability("Unknown");
        e.logind.error = "Permission denied";
        availability("Permission denied");
        e.logind = {"challenge", {}};
        availability("Available with authorization");
        e.sleepModesError = "Permission denied";
        availability("Permission denied");
        e.sleepModesError = "Read failed";
        availability("Unknown");
        e.sleepModesError.clear();
        e.lockdown.text = "none [integrity] confidentiality";
        e.states.text = "freeze mem";
        availability("Unavailable");
        e.states.text += " disk";
        availability("Available with authorization");
        e.sleepModes.clear();
        availability("Unavailable");
        e.sleepModes = {"platform", "shutdown"};
        e.swaps.text = empty;
        e.secureBoot = 1;
        e.lockdown.text = "[none] integrity confidentiality";
        e.newPath = "/fixture.swap";
        e.newBacking = "/dev/vda1";
        e.rootFs = "ext4";
        e.freeBytes = 20LL << 30;
        refresh();
        auto *form = hib->mainUi()->findChild<QObject *>("sleepSettings");
        QVERIFY(form && form->property("canToggle").toBool());
        QVERIFY(sleep.contains("Secure Boot") && sleep.contains("Enabled"));
        auto *power = form->findChild<QQuickItem *>("powerSettings");
        QVERIFY(power && !power->isVisible());
        auto *first = form->findChild<QQuickItem *>("suspendFirst");
        QVERIFY(first && first->isVisible());
        e.states.text = "disk";
        refresh();
        QVERIFY(!first->isVisible());
        QVERIFY(form->property("canToggle").toBool());
        e.states.text = "freeze mem";
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        QVERIFY(!sleep.join('|').contains("Lockdown can block"));
        e.lockdown.text = "none [integrity] confidentiality";
        refresh();
        QVERIFY(sleep.join('|').contains("Secure Boot is on.") && sleep.join('|').contains("Lockdown can block"));
        QVERIFY(sleep.join('|').contains("Use Sleep for short breaks"));
        bool available = false;
        QVERIFY(QMetaObject::invokeMethod(hib, "powerSettingsAvailable", Q_RETURN_ARG(bool, available)));
        QCOMPARE(power->isVisible(), available);
        e.states.text = "freeze mem disk";
        refresh(false);
        QVERIFY(form->property("canToggle").toBool());
        QVERIFY(sleep.join('|').contains("offers hibernation with lockdown active"));
        QVERIFY(!sleep.join('|').contains("Lockdown can block"));
        e.sleepModes.clear();
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        QVERIFY(sleep.join('|').contains("No usable hibernation mode"));
        e.sleepModes = {"platform"};
        e.secureBoot = 0;
        e.lockdown.text = "none integrity [confidentiality]";
        refresh();
        QVERIFY(form->property("canToggle").toBool());
        e.states.text = "freeze";
        refresh();
        QVERIFY(sleep.join('|').contains("Lockdown can block"));
        QVERIFY(!sleep.join('|').contains("Secure Boot is on."));
        QVERIFY(!power->isVisible());
        e.sleepGrub = Sleep::bootConfig("/pse.swap", "root-id", 32);
        e.sleepInit = Sleep::initConfig("root-id");
        e.sleepPolicy = Sleep::sleepConfig(true, 0, {});
        refresh();
        QVERIFY(form->property("canToggle").toBool());
        QVERIFY(!form->property("canTest").toBool());
        form->setProperty("enabledNow", false);
        QVERIFY(form->property("changed").toBool());
        e.secureBoot = -1;
        e.lockdown = {{}, "Permission denied"};
        e.states = {{}, "Unavailable"};
        refresh();
        QVERIFY(sleep.join('|').contains("Could not check whether"));
        QVERIFY(!sleep.join('|').contains("Lockdown can block"));
    }

    void automaticResume()
    {
        auto &e = source.data;
        e.automaticResume = true;
        e.sleepError = "Boot repair unavailable";
        e.swaps.text += "/dev/zram0 partition 8192 0 100\n";
        e.fstabBytes = "/dev/vda2 none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        refresh();
        auto *form = hib->mainUi()->findChild<QObject *>("sleepSettings");
        QVERIFY(form && !form->property("canToggle").toBool());
        const auto policy = [&] { return form->property("policy").toMap(); };
        e.systemSleep.text = "[Sleep]\nAllowHibernation=yes";
        refresh();
        auto *swap = vm->mainUi()->findChild<QObject *>("swapSettings");
        QVERIFY(swap && policy()["enabled"].toBool());
        const auto protectedDisks = [&] { return vm->property("setup").toMap()["protectAuto"].toInt(); };
        QCOMPARE(protectedDisks(), 1);
        e.grub.text = "GRUB_CMDLINE_LINUX=noresume";
        refresh();
        QVERIFY(!policy()["automatic"].toBool() && policy()["enabled"].toBool() && form->property("canToggle").toBool());
        QVERIFY(!sleep.contains("Automatic (systemd and EFI)") && protectedDisks() == 1);
        e.grub.text.clear();
        refresh();
        QVERIFY(!swap->property("enabledNow").toBool() && swap->property("atBoot").toBool());
        swap->setProperty("enabledNow", true);
        QVERIFY(swap->property("issue").toString().isEmpty());
        e.units << Unit{"/etc/systemd/system/other.swap", {"[Swap]\nWhat=/other", {}}};
        e.wantedUnits << "other.swap";
        refresh();
        QCOMPARE(protectedDisks(), 2);
        swap->setProperty("enabledNow", true);
        QVERIFY(swap->property("issue").toString().contains("Check Hibernation before adding"));
        e.units.clear();
        e.wantedUnits.clear();
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no\nAllowHybridSleep=yes";
        refresh();
        QVERIFY(!policy()["enabled"].toBool() && protectedDisks() == 1);
        e.systemSleep.text = "[Sleep]";
        e.logind = {"na", {}};
        refresh();
        QVERIFY(policy()["enabled"].toBool() && policy()["path"].toString().isEmpty());
        QVERIFY(form->property("canToggle").toBool() && protectedDisks() == 1);
        e.swaps.text += "/dev/vda2 partition 4096 0 4\n";
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        QVERIFY(policy()["error"].toString().isEmpty() && !form->property("storageIssue").toString().isEmpty());
        QVERIFY(!sleep.join('|').contains("supports EFI resume"));
        QVERIFY(!vm->property("setup").toMap()["protectAuto"].toBool());
        QVERIFY(sleep.contains("Automatic (systemd and EFI)"));
        e.systemSleep.text = "[Sleep]\nAllowHibernation=yes";
        e.offset.text = "42";
        refresh();
        QVERIFY(!policy()["automatic"].toBool() && !sleep.contains("Automatic (systemd and EFI)"));
        QVERIFY(sleep.join('|').contains("A resume offset needs a device"));
        QVERIFY(policy()["enabled"].toBool() && policy()["path"].toString().isEmpty());
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.offset = {"0", "Permission denied"};
        refresh();
        QVERIFY(!policy()["automatic"].toBool() && !sleep.contains("Automatic (systemd and EFI)"));
        QVERIFY(sleep.join('|').contains("Check device identity"));
        QVERIFY(policy()["enabled"].toBool() && form->property("canToggle").toBool());
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        refresh();
        QVERIFY(!policy()["enabled"].toBool() && !vm->property("setup").toMap()["protectAuto"].toBool());
        e.systemSleep.text = "[Sleep]";
        e.offset.error.clear();
        e.swaps.text.replace("partition 4096", "partition 8192");
        refresh();
        QVERIFY(form->property("canToggle").toBool() && policy()["enabled"].toBool());
        const auto unavailable = policy()["warning"].toString();
        QVERIFY(!policy()["canRequest"].toBool() && unavailable.contains("cannot hibernate right now"));
        e.systemSleep.text += "\nAllowSuspend=maybe";
        refresh();
        const auto warning = policy()["warning"].toString();
        QVERIFY(warning.contains("Check existing systemd sleep overrides") && warning.contains(unavailable));
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        refresh();
        QVERIFY(form->property("canToggle").toBool());
        QCOMPARE(policy()["path"].toString(), "/dev/vda2");
        QVERIFY(policy()["automatic"].toBool() && policy()["policyOnly"].toBool());
        QVERIFY(!form->property("enabledNow").toBool() && !policy()["pending"].toBool());
        QVERIFY(sleep.join('|').contains("supports EFI resume"));
        const auto startup = e.fstabBytes;
        e.fstabBytes = startup + "/other none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        QVERIFY(form->property("storageIssue").toString().contains("now and at startup"));
        e.fstabBytes = startup + "/other none swap noauto 0 0\n";
        e.fstab.text = e.fstabBytes;
        refresh();
        QVERIFY(policy()["path"] == "/dev/vda2" && form->property("canToggle").toBool());
        const auto manualStamp = policy()["stamp"];
        const auto manual = e.fstabBytes;
        for (const auto option : {"requires", "wants", "onfailure", "after"}) {
            e.fstabBytes = manual + "tmpfs /data tmpfs size=1m,x-systemd." + option + "=other.swap 0 0\n";
            e.fstab.text = e.fstabBytes;
            refresh();
            const bool requested = QByteArrayView(option) != "after";
            QCOMPARE(policy()["path"].toString().isEmpty(), requested);
            QCOMPARE(field(memory, "/other", "Configuration").contains("requested by another unit"), requested);
        }
        e.fstabBytes = manual;
        e.fstab.text = manual;
        e.wantedUnits << "%i.swap";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        QVERIFY(field(memory, "/other", "Configuration").contains("startup unknown"));
        for (const auto &choice : vm->property("setup").toMap()["choices"].toList())
            QVERIFY(choice.toMap()["path"] != "/dev/vda2" && choice.toMap()["path"] != "/other");
        e.wantedUnits.clear();
        e.wantedUnits << "other.swap";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        QVERIFY(policy()["stamp"] != manualStamp);
        QVERIFY(field(memory, "/other", "Configuration").contains("requested by another unit"));
        e.units << Unit{"/etc/systemd/system/other.swap", {"[Swap]\nWhat=/other", {}}};
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        e.units.first().path = "/run/systemd/generator/other.swap";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        e.wantedUnits.clear();
        refresh();
        QVERIFY(policy()["path"] == "/dev/vda2" && form->property("canToggle").toBool());
        e.units.clear();
        e.fstabBytes = "";
        e.fstab.text.clear();
        refresh();
        QVERIFY(form->property("area").isNull() && !sleep.join('|').contains("supports EFI resume"));
        e.systemSleep.text = "[Sleep]\nAllowHibernation=yes";
        refresh();
        QCOMPARE(protectedDisks(), 1);
        QVERIFY(swap->property("enabledNow").toBool() && !swap->property("atBoot").toBool());
        swap->setProperty("atBoot", true);
        QVERIFY(swap->property("changed").toBool() && swap->property("issue").toString().isEmpty());
        swap->setProperty("enabledNow", false);
        QVERIFY(!swap->property("issue").toString().isEmpty());
        e.fstabBytes = "/other none swap noauto,auto 0 0\n";
        e.fstab.text = e.fstabBytes;
        refresh();
        QCOMPARE(protectedDisks(), 2);
        swap->setProperty("atBoot", true);
        QVERIFY(swap->property("issue").toString().contains("Check Hibernation before adding"));
        e.fstabBytes = "/other none swap auto,noauto 0 0\n";
        e.fstab.text = e.fstabBytes;
        refresh();
        QCOMPARE(protectedDisks(), 1);
        swap->setProperty("atBoot", true);
        QVERIFY(swap->property("issue").toString().isEmpty());
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        e.fstabBytes = startup;
        e.fstab.text = startup;
        e.initResume.error = "Permission denied";
        refresh();
        QVERIFY(!form->property("canToggle").toBool() && !sleep.join('|').contains("supports EFI resume"));
        e.initResume.error.clear();
        e.logind = {{}, "Permission denied"};
        e.systemSleep.text = "[Sleep]\n# AllowHibernation=yes";
        refresh();
        QVERIFY(!form->property("canToggle").toBool() && !form->property("enabledNow").toBool());
        QVERIFY(policy()["error"].toString().contains("Administrator"));
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        const auto states = e.states;
        const auto modes = e.sleepModes;
        const auto denied = e.logind;
        for (const auto &response : {Reading{"na", {}}, denied}) {
            e.logind = response;
            e.states = {{}, "Permission denied"};
            refresh();
            QVERIFY(!policy()["supported"].toBool() && protectedDisks() == 1);
            e.states = states;
            e.sleepModes.clear();
            refresh();
            QVERIFY(!policy()["supported"].toBool() && protectedDisks() == 1);
            e.states.text = "freeze mem";
            refresh();
            QCOMPARE(protectedDisks(), 0);
            e.states = states;
            e.sleepModes = modes;
        }
        const auto singleDisk = e.swaps.text;
        e.swaps.text += "/unknown file 4096 0 30\n";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && policy()["error"].toString().contains("Administrator"));
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.logind = {"na", {}};
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && policy()["error"].toString().isEmpty());
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.swaps.text = singleDisk;
        e.logind = {"challenge", {}};
        refresh();
        QVERIFY(form->property("enabledNow").toBool() && !form->property("canTest").toBool());
        e.logind = {"no", {}};
        refresh();
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        refresh();
        QVERIFY(form->property("canToggle").toBool() && !form->property("enabledNow").toBool());
        QVERIFY(!vm->property("setup").toMap()["protectAuto"].toBool());
        const auto disabled = e.systemSleep.text;
        for (const QString key : {"AllowHybridSleep", "AllowSuspendThenHibernate"}) {
            e.systemSleep.text = disabled + "\n" + key + "=on\nAllowSuspend=maybe";
            refresh();
            const auto guarded = vm->property("setup").toMap();
            QVERIFY(!policy()["enabled"].toBool() && guarded["protectAuto"].toBool());
            QVERIFY(policy()["warning"].toString().contains("Check existing systemd sleep overrides"));
            QVERIFY(policy()["warning"].toString().contains("still needs swap"));
            QVERIFY(guarded["choices"].toList().first().toMap()["guarded"].toBool());
            e.systemSleep.text += "\n" + key + "=no";
            refresh();
            QVERIFY(!vm->property("setup").toMap()["protectAuto"].toBool());
        }
        e.systemSleep.text = disabled;
        refresh();
        const auto stamp = policy()["stamp"];
        e.logind = {"na", {}};
        e.sleepPolicy = Sleep::policyConfig(true, 90, {});
        e.systemSleep.text += "\n" + Sleep::policyBlock(e);
        refresh();
        QVERIFY(policy()["stamp"] != stamp && policy()["error"].toString().isEmpty());
        QVERIFY(form->property("enabledNow").toBool() && !form->property("canTest").toBool());
        QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        QCOMPARE(form->property("minutes").toInt(), 90);
        const auto savedStamp = policy()["stamp"];
        const auto checkSavedPolicy = [&] {
            refresh();
            QVERIFY(policy()["policyOnly"].toBool() && !policy()["automatic"].toBool());
            QVERIFY(policy()["enabled"].toBool() && policy()["stamp"] != savedStamp);
            QVERIFY(form->property("canToggle").toBool() && !form->property("canTest").toBool());
            QVERIFY(form->property("area").isNull() && !form->property("changed").toBool());
            QVERIFY(form->property("storageIssue").toString().contains("Check the boot settings"));
            QVERIFY(!form->property("storageIssue").toString().contains("now and at startup"));
            QVERIFY(vm->property("setup").toMap()["protectAuto"].toBool());
        };
        e.automaticResume = false;
        checkSavedPolicy();
        e.automaticResume = true;
        e.offset.text = "42";
        checkSavedPolicy();
        e.offset = {"0", "Permission denied"};
        checkSavedPolicy();
        e.offset.error.clear();
        const auto commandLine = e.commandLine.text;
        e.commandLine.text += " noresume";
        checkSavedPolicy();
        e.commandLine.text = commandLine;
        refresh();
        QVERIFY(policy()["automatic"].toBool() && policy()["stamp"] == savedStamp);
        e.systemSleep.error = "Permission denied";
        refresh();
        QVERIFY(policy()["unknown"].toBool());
        const auto setup = vm->property("setup").toMap();
        QVERIFY(setup["protectAuto"].toBool());
        QVERIFY(setup["choices"].toList().first().toMap()["guarded"].toBool());
        e.systemSleep.error.clear();
        const auto previous = e.swaps.text;
        e.swaps.text += "/unknown file 4096 0 30\n";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty());
        QVERIFY(form->property("canToggle").toBool() && form->property("enabledNow").toBool());
        QVERIFY(form->property("area").isNull() && !form->property("canTest").toBool());
        QVERIFY(!form->property("changed").toBool() && !hib->needsSave());
        form->setProperty("enabledNow", false);
        QVERIFY(form->property("changed").toBool());
        e.swaps.text = previous;
        e.systemSleep.text.clear();
        e.sleepPolicy = {};
        e.commandLine.text += " noresume";
        refresh();
        QVERIFY(!policy()["automatic"].toBool() && !form->property("canToggle").toBool());
        e.commandLine.text = "quiet";
        e.fstabBytes.clear();
        e.fstab.text.clear();
        e.swaps.text = "Filename Type Size Used Priority\n/dev/mapper/vg-swap partition 8192 0 4\n";
        e.crypttab.text = "safe UUID=luks-id /dev/urandom swap";
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty());
        QVERIFY(!form->property("canTest").toBool());

        e.swaps.text = "Filename Type Size Used Priority\n/swap file 8192 0 4\n";
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no";
        auto &mapping = source.mappings["/swap"];
        mapping = {"/dev/vda1", "ext4", {{}, "Permission denied"}, 4096};
        refresh();
        QVERIFY(policy()["path"].toString().isEmpty() && !form->property("canToggle").toBool());
        QVERIFY(form->property("storageIssue").toString().contains("Check as Administrator"));
        mapping.position = {"42", {}};
        refresh();
        QVERIFY(policy()["uuid"].toString().isEmpty());
        QVERIFY(form->property("storageIssue").toString().contains("page-aligned"));
        mapping.position = {"8192", {}};
        refresh();
        QCOMPARE(policy()["path"].toString(), "/swap");
        QCOMPARE(policy()["offset"].toString(), "2");
    }

    void externalSleep()
    {
        auto &e = source.data;
        e.swaps.text += "/dev/vda2 partition 8192 0 4\n";
        e.fstabBytes = "/dev/vda2 none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.sleepModes = {"platform", "shutdown"};
        e.sleepError = "External boot arguments";
        e.commandLine.text += " resume=UUID=swap-id";
        e.resume.text = "8:2";
        e.systemSleep.text = "[Sleep]\nHibernateDelaySec=7200\nHibernateMode=platform";
        refresh();
        auto *form = hib->mainUi()->findChild<QObject *>("sleepSettings");
        QVERIFY(form && form->property("canToggle").toBool());
        QVERIFY(form->property("enabledNow").toBool());
        QCOMPARE(form->property("minutes").toInt(), 120);
        QCOMPARE(form->property("mode").toString(), "platform");
        QVERIFY(form->property("canTest").toBool());
        QVERIFY(!form->property("changed").toBool());
        form->setProperty("enabledNow", false);
        QVERIFY(form->property("changed").toBool());
        hib->load();
        QVERIFY(form->property("enabledNow").toBool());
        e.systemSleep.error = "Permission denied";
        refresh();
        QVERIFY(form->property("policy").toMap()["unknown"].toBool());
        QVERIFY(!form->property("enabledNow").toBool());
        QVERIFY(!form->property("canToggle").toBool());
        QCOMPARE(form->property("minutes").toInt(), 0);
        e.systemSleep.error.clear();
        refresh();
        const auto before = form->property("policy").toMap()["stamp"];
        e.sleepPolicy = Sleep::policyConfig(false, 120, "platform");
        e.systemSleep.text += "\n" + Sleep::policyBlock(e);
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
        QVERIFY(form->property("canToggle").toBool());
        QCOMPARE(form->property("index").toInt(), 0);
        QCOMPARE(form->property("minutes").toInt(), 120);
        QCOMPARE(form->property("mode").toString(), "platform");
        QVERIFY(before != form->property("policy").toMap()["stamp"]);
        e.systemSleep.text += "\n[Sleep]\nAllowHibernation=yes";
        refresh();
        QVERIFY(form->property("enabledNow").toBool());
        QVERIFY(!form->property("canToggle").toBool());
        e.sleepPolicy = {};
        e.systemSleep.text = "[Sleep]\nHibernateDelaySec=1h\nAllowHibernation=no\nAllowHibernation=maybe"
                             "\nAllowSuspendThenHibernate=yes\nHibernateMode=platform shutdown";
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
        QCOMPARE(form->property("minutes").toInt(), 60);
        const auto policy = form->property("policy").toMap();
        QVERIFY(policy["suspendFirst"].toBool());
        QVERIFY(policy["modeAvailable"].toBool());
        QCOMPARE(policy["mode"].toString(), "platform shutdown");
        QVERIFY(!policy["warning"].toString().isEmpty());
        e.systemSleep.text = "[Sleep]\nAllowHibernation=no\nHibernateDelaySec=60min";
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
        form->setProperty("enabledNow", true);
        QCOMPARE(form->property("minutes").toInt(), 60);
        e.systemSleep.text += "\nAllowSuspendThenHibernate=no";
        refresh();
        QCOMPARE(form->property("minutes").toInt(), 0);
        e.systemSleep.text = "[Sleep]\nHibernateDelaySec=90s";
        refresh();
        QVERIFY(form->findChild<QObject *>("suspendFirst")->property("checked").toBool());
        form->setProperty("mode", "shutdown");
        QVERIFY(form->property("issue").toString().contains("whole minutes"));
        auto *input = form->findChild<QObject *>("sleepDelay");
        input->setProperty("value", 2);
        QVERIFY(QMetaObject::invokeMethod(input, "valueModified"));
        QVERIFY(form->property("issue").toString().isEmpty());
        QCOMPARE(form->property("minutes").toInt(), 2);
        e.systemSleep.text += "\nAllowHibernation=no\nAllowSuspendThenHibernate=yes";
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
        QVERIFY(form->property("issue").toString().contains("whole minutes"));
        e.swaps.text.replace("partition 8192", "partition 4096");
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        QVERIFY(sleep.join('|').contains("Check the current resume target /dev/vda2"));
        e.states.text = "freeze mem";
        refresh();
        QVERIFY(!sleep.join('|').contains("Check the current resume target"));
        e.swaps.text.replace("partition 4096", "partition 8192");
        e.states.text = "disk";
        refresh();
        QVERIFY(form->property("issue").toString().contains("Clear the suspend option"));
        e.states.text = "freeze mem disk";
        e.systemSleep.text = "[Sleep]\nHibernateDelaySec=1h 30min";
        refresh();
        QCOMPARE(form->property("minutes").toInt(), 90);
        e.systemSleep.text = "[Sleep]\nAllowSuspendThenHibernate=yes";
        refresh();
        QCOMPARE(form->property("minutes").toInt(), -1);
        QVERIFY(form->findChild<QObject *>("suspendFirst")->property("checked").toBool());
        QVERIFY(!form->property("changed").toBool());
        e.sleepPolicy = Sleep::policyConfig(true, -1, {});
        e.systemSleep.text = "[Sleep]\nHibernateDelaySec=90min\n" + Sleep::policyBlock(e);
        refresh();
        QVERIFY(form->property("canToggle").toBool());
        QCOMPARE(form->property("minutes").toInt(), 90);
        e.systemSleep.text += "\n[Sleep]\nAllowHibernation=\\\n no";
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
        e.systemSleep.text = "[Sleep]\nAllowSuspendThenHibernate=yes";
        e.sleepPolicy = Sleep::policyConfig(true, 30, {});
        e.systemSleep.text += "\n" + Sleep::policyBlock(e);
        refresh();
        auto *delay = form->findChild<QObject *>("sleepDelay");
        QVERIFY(delay);
        QCOMPARE(delay->property("from").toInt(), 0);
        QCOMPARE(form->property("minutes").toInt(), 30);
        e.systemSleep.text.prepend("[Sleep]\nHibernateDelaySec=90min\n");
        e.systemSleep.text += "\n# /etc/systemd/sleep.conf.d/other.conf\nAllowHibernation=no";
        refresh();
        QCOMPARE(delay->property("from").toInt(), 1);
        QVERIFY(form->property("enabledNow").toBool());
        e.systemSleep.text.replace("HibernateDelaySec=90min", "HibernateDelaySec=\n[Other]\nHibernateDelaySec=45min");
        refresh();
        QCOMPARE(delay->property("from").toInt(), 0);
        e.sleepPolicy = {};
        e.resume.text = "8:99";
        e.sleepError.clear();
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        e.resume.text = "8:2";
        e.offset.error = "Unavailable";
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        e.offset.error.clear();
        e.systemSleep.text.clear();
        e.commandLine.text += " noresume";
        refresh();
        QVERIFY(!form->property("canTest").toBool());
        e.swaps.text = "Filename Type Size Used Priority\n";
        fileSwap();
        e.commandLine.text = "resume=UUID=root-id resume_offset=32";
        e.resume.text = "8:1";
        e.offset.text = "32";
        source.mappings["/swap file"].position = {{}, "Permission denied"};
        refresh(false);
        QCOMPARE(sleep.count("/swap file"), 1);
        QVERIFY(!sleep.contains("Physical offset (pages)"));
        QVERIFY(form->property("enabledNow").toBool());
        QCOMPARE(form->property("policy").toMap()["offset"].toString(), "32");
        QVERIFY(sleep.contains("Permission denied") && sleep.join('|').contains("Check as Administrator to verify the swap file"));
        e.swaps.text += "/second file 4096 0 2\n";
        source.mappings["/second"] = source.mappings["/swap file"];
        refresh();
        QVERIFY(!form->property("canToggle").toBool());
        source.mappings["/second"].position = {"524288", {}};
        source.mappings["/swap file"].position = {"1048576", {}};
        refresh();
        QCOMPARE(form->property("policy").toMap()["path"].toString(), "/second");
        e.resume.text = "0:0";
        refresh();
        QVERIFY(!form->property("enabledNow").toBool());
    }

    void sleepSettings()
    {
        auto &e = source.data;
        e.fstabBytes = "/dev/vda2 none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.sleepModes = {"shutdown", "platform"};
        e.swaps.text += "/dev/vda2 partition 4096 0 -2\n/dev/zram0 partition 8192 0 5\n";
        refresh();
        auto *form = hib->mainUi()->findChild<QObject *>("sleepSettings");
        QVERIFY(form);
        QVERIFY(!form->property("canToggle").toBool());
        e.swaps.text.replace("partition 4096", "partition 8192");
        refresh();
        auto *selector = form->findChild<QQuickItem *>("resumeArea");
        QVERIFY(selector);
        QVERIFY(form->property("canToggle").toBool());
        QVERIFY(!selector->isEnabled());
        form->setProperty("enabledNow", true);
        QVERIFY(selector->isEnabled());
        QCOMPARE(selector->property("count").toInt(), 1);
        QVERIFY(form->property("changed").toBool());
        hib->load();
        QVERIFY(!selector->isEnabled());
        e.sleepGrub = Sleep::bootConfig("/dev/vda2", "swap-id", 0);
        e.sleepInit = Sleep::initConfig("swap-id");
        e.sleepPolicy = Sleep::sleepConfig(true, 90, "shutdown");
        const auto validGrub = e.sleepGrub;
        e.sleepGrub = "# This is a different setting SENTINEL\nresume=UUID=SENTINEL";
        refresh();
        const auto invalid = form->property("policy").toMap();
        QVERIFY(invalid["unknown"].toBool() && !invalid["error"].toString().isEmpty());
        QVERIFY(invalid["path"].toString().isEmpty() && invalid["uuid"].toString().isEmpty() && invalid["mode"].toString().isEmpty());
        QVERIFY(!selector->isEnabled());
        e.sleepGrub = validGrub;
        refresh();
        QCOMPARE(form->property("policy").toMap()["path"], "/dev/vda2");
        QVERIFY(selector->isEnabled());
        QCOMPARE(form->property("mode").toString(), "shutdown");
        QCOMPARE(form->property("minutes").toInt(), 90);
        QVERIFY(!form->property("changed").toBool());
        QVERIFY(Sleep::settings(e)["pending"].toBool());
        e.systemSleep.text = Sleep::policyBlock(e) + "\n# /etc/systemd/sleep.conf.d/99-other.conf\n[Sleep]\nAllowHibernation=no\nHibernateMode=platform";
        e.sleepError = "Conflicting sleep settings";
        const auto blocks = e.blocks.text;
        e.blocks.text.replace("\"blockdevices\": [", "\"blockdevices\": [{\"name\":\"/dev/vda0\",\"maj:min\":\"8:0\",\"type\":\"part\",\"fstype\":\"swap\",\"uuid\":\"earlier\"},");
        e.fstabBytes += "/dev/vda0 none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.swaps.text += "/dev/vda0 partition 8192 0 1\n";
        e.commandLine.text += " resume=UUID=swap-id";
        e.resume.text = "8:0";
        refresh();
        QCOMPARE(selector->property("count").toInt(), 2);
        QCOMPARE(selector->property("currentIndex").toInt(), 1);
        e.blocks.text = blocks;
        e.fstabBytes = "/dev/vda2 none swap defaults 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.swaps.text.remove("/dev/vda0 partition 8192 0 1\n");
        e.resume.text = "0:0";
        QVERIFY(!form->property("enabledNow").toBool());
        QVERIFY(!form->property("canToggle").toBool());
        QCOMPARE(form->property("mode").toString(), "platform");
        QVERIFY(form->property("policy").toMap()["pending"].toBool());
        e.systemSleep.text.clear();
        e.sleepError.clear();
        QVERIFY(!Sleep::settings(e)["pending"].toBool());
        refresh();
        QVERIFY(!form->property("canTest").toBool());
        e.resume.text = "8:2";
        e.offset.text = "1";
        refresh();
        QVERIFY(!form->property("canTest").toBool());
        e.offset.text = "0";
        refresh();
        QVERIFY(form->property("canTest").toBool());
        e.grub.text = "GRUB_CMDLINE_LINUX=quiet\n" + e.sleepGrub;
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.grub.text.replace("quiet", "$unknown");
        refresh();
        QVERIFY(resumeUnknown());
        e.grub.text.clear();
        e.blocks.text.replace("8:2", "1:2");
        refresh();
        QCOMPARE(selector->property("count").toInt(), 0);
        e.blocks.text.replace("1:2", "8:2");
        e.sleepGrub = Sleep::bootConfig("/dev/vda2", "wrong", 0);
        e.sleepInit = Sleep::initConfig("wrong");
        e.commandLine.text = "resume=UUID=wrong";
        refresh();
        QVERIFY(!form->property("canTest").toBool());
        e.sleepModes.removeAll("shutdown");
        refresh();
        QVERIFY(!Sleep::settings(e)["modeAvailable"].toBool());
        QVERIFY(!form->property("changed").toBool());
        QVERIFY(form->property("issue").toString().contains("unavailable"));
        hib->defaults();
        QVERIFY(form->property("mode").toString().isEmpty());
        QVERIFY(form->property("issue").toString().isEmpty());
        hib->load();
        QVERIFY(!form->property("changed").toBool());
        e.sleepPolicy += "\nAllowHibernation=no";
        refresh();
        QVERIFY(!form->property("issue").toString().isEmpty());
        QVERIFY(!selector->isEnabled());
        e.sleepPolicy = Sleep::sleepConfig(false, 0, {});
        e.sleepInit = Sleep::initConfig({});
        e.sleepGrub = Sleep::bootConfig({}, {}, 0);
        QVERIFY(Sleep::settings(e)["error"].toString().isEmpty());
        QVERIFY(!Sleep::settings(e)["enabled"].toBool());
        e.sleepGrub = Sleep::bootConfig("/pse.swap", "root-id", 100);
        e.sleepInit = Sleep::initConfig("root-id");
        e.sleepPolicy = Sleep::sleepConfig(true, 0, {});
        e.commandLine.text = "resume=UUID=root-id resume_offset=99";
        QVERIFY(Sleep::settings(e)["pending"].toBool());
        for (const auto &conflict : {" noresume", " resume_offset=120", " resume=UUID=other", " hibernate=noresume"}) {
            e.commandLine.text = QString("resume=UUID=root-id resume_offset=100") + conflict;
            QVERIFY(Sleep::settings(e)["pending"].toBool());
        }
        e.commandLine.text = "quiet -- resume=UUID=root-id resume_offset=100";
        QVERIFY(Sleep::settings(e)["pending"].toBool());
        e.commandLine.text = "resume=UUID=root-id resume_offset=100";
        QVERIFY(!Sleep::settings(e)["pending"].toBool());
    }

    void swapStopSafety()
    {
        auto &e = source.data;
        e.swaps.text += "/a file 2048 1024 -2\n/b file 4096 0 -3\n";
        e.memory.text = "MemAvailable: 525312 kB";
        QVERIFY(enoughMemoryToStop("/a", e));
        e.memory.text = "MemAvailable: 525311 kB";
        QVERIFY(!enoughMemoryToStop("/a", e));
        QVERIFY(enoughMemoryToStop("/b", e));
        QVERIFY(!enoughMemoryToStop("/missing", e));
        e.memory.error = "inaccessible";
        QVERIFY(!enoughMemoryToStop("/b", e));
        e.memory.error.clear();
        e.swaps.text += "malformed";
        QVERIFY(!enoughMemoryToStop("/b", e));
    }

    void swapMethods()
    {
        auto &e = source.data;
        const auto full = R"({"type":"disk","pttype":"gpt","size":4294967296,"children":[{"type":"part","start":2048,"size":4292870144}]})";
        const auto disks = e.blocks.text;
        e.blocks.text = R"({"blockdevices":[]})";
        refresh();
        auto &view = Inventory::instance().setup;
        const auto status = [&](int index) { return view["methods"].toList().at(index).toMap()["available"]; };
        QCOMPARE(view["methods"].toList().size(), 7);
        for (int index : {1, 2, 4})
            QCOMPARE(status(index), false);
        for (int index : {0, 3, 5, 6})
            QVERIFY(!status(index).isValid());
        e.blocks.text = QString(R"({"blockdevices":[%1,%1,{"type":"disk","pttype":"gpt","size":1075838975}]})").arg(full);
        e.newPath = "/fixture.swap";
        e.freeBytes = (3LL << 30) - 1;
        e.compression = 0;
        refresh();
        QCOMPARE(status(0), false);
        QCOMPARE(status(3), false);
        QCOMPARE(status(6), true);
        ++e.freeBytes;
        e.blocks.text.replace("1075838975", "1075838976");
        e.zramManaged = true;
        refresh();
        QCOMPARE(status(0), true);
        QCOMPARE(status(3), true);
        QCOMPARE(status(6), true);
        QVERIFY(view["zram"].toBool() && !status(5).isValid());
        e.blocks.text.replace("1075838976", "null");
        refresh();
        QVERIFY(!status(3).isValid());
        e.blocks.text = disks;
        auto *root = vm->mainUi();
        auto *tabs = root->findChild<QObject *>("swapTabs");
        QVERIFY(tabs);
        auto checkReason = [&](int row, const QString &expected) {
            refresh();
            tabs->setProperty("currentIndex", 1);
            const auto buttons = cards(root, "swapMethod");
            QCOMPARE(buttons.size(), 7);
            buttons.at(row)->setProperty("checked", true);
            QVERIFY(labels(root).contains(expected));
            buttons.at(row)->setProperty("checked", false);
            tabs->setProperty("currentIndex", 0);
        };
        checkReason(6, "Available. Recommended with disk swap.");
        e.compression = 1;
        checkReason(6, "Enabled. Compresses pages before writing to swap.");
        QCOMPARE(status(6), true);
        checkReason(5, "Configured but inactive. Check the zram manager before adding disk swap.");
        e.swaps.text += "/dev/zram0 partition 8192 0 10\n";
        checkReason(5, "Active. Keep the current manager. RAM cannot store a hibernation image.");
        const auto publicAreas = e.swaps.text;
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QVERIFY(QFile::setPermissions(directory.path(), {}));
        e.fstabBytes = directory.filePath("private.swap").toUtf8() + " none swap defaults 0 0\n";
        refresh();
        QCOMPARE(status(1), false);
        QVERIFY(QFile::setPermissions(directory.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const QFileInfo parent("/root");
        if (parent.isDir() && !parent.isSymLink() && parent.ownerId() == 0
            && !(parent.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther))
            && access("/root", X_OK) && errno == EACCES) {
            const QString hidden = "/root/private.swap";
            e.fstabBytes = hidden.toUtf8() + " none swap defaults 0 0\n";
            for (bool active : {false, true}) {
                if (active) {
                    e.swaps.text += hidden + " file 8192 0 2\n";
                    source.mappings[hidden].position.error = "Permission denied";
                }
                refresh();
                QVERIFY(!status(1).isValid());
                const auto reason = view["methods"].toList().at(1).toMap()["detail"].toString();
                QVERIFY(reason.contains("Permission denied") && reason.contains("Check as Administrator"));
            }
            e.fstabBytes.replace("defaults", "discard");
            refresh();
            QCOMPARE(status(1), false);
        }
        e.fstabBytes.clear();
        e.swaps.text = publicAreas;
        refresh();
        for (int index : {2, 4, 5})
            QCOMPARE(status(index), true);

        QQuickWindow window;
        root->setParentItem(window.contentItem());
        const auto detach = qScopeGuard([&] { root->setParentItem(nullptr); });
        window.resize(640, 580);
        root->setSize(window.size());
        tabs->setProperty("currentIndex", 1);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const auto rows = cards(root, "swapMethod");
        const auto icons = cards(root, "methodStatus");
        QCOMPARE(rows.size(), 7);
        QCOMPARE(icons.size(), rows.size());
        QTRY_VERIFY(icons.first()->width() > 0);
        for (int i = 0; i < rows.size(); ++i) {
            const auto method = view["methods"].toList().at(i).toMap();
            auto *button = rows.at(i);
            const auto reason = method["detail"].toString();
            QVERIFY(!reason.isEmpty() && !labels(root).contains(reason));
            auto *accessible = QAccessible::queryAccessibleInterface(button);
            QVERIFY(accessible);
            const QString name = status(i).isValid() ? (status(i).toBool() ? "Available" : "Unavailable") : "Unknown";
            QCOMPARE(accessible->text(QAccessible::Name), method["name"].toString() + ", " + name);
            QCOMPARE(icons.at(i)->mapToScene({}).x(), icons.first()->mapToScene({}).x());
            QCOMPARE(icons.at(i)->property("source").toString(), !status(i).isValid() ? "question-symbolic"
                     : status(i).toBool() ? "dialog-ok-symbolic" : "window-close-symbolic");
            button->forceActiveFocus();
            QTest::keyClick(&window, Qt::Key_Space);
            QVERIFY(labels(root).contains(reason));
            QCOMPARE(accessible->text(QAccessible::Description), reason);
            QTest::keyClick(&window, Qt::Key_Space);
            QVERIFY(!labels(root).contains(reason));
        }
        tabs->setProperty("currentIndex", 0);
    }

    void swapSetupControls()
    {
        auto &e = source.data;
        const auto devices = e.blocks.text;
        e.blocks.text = R"({"blockdevices":[{"name":"/dev/vda","maj:min":"8:0","type":"disk","fstype":null,"pttype":"gpt","size":21474836480,"children":[{"name":"/dev/vda1","maj:min":"8:1","type":"part","fstype":"ext4","uuid":"root-id","start":2048,"size":21472739328}]}]})";
        e.newBacking = "/dev/vda1";
        e.memory.text = "MemTotal: 16777216 kB\nMemAvailable: 4194304 kB\nSwapTotal: 0 kB\nSwapFree: 0 kB";
        e.newPath = "/fixture.swap";
        e.rootFs = "ext4";
        e.freeBytes = 20LL << 30;
        e.compression = 0;
        refresh();
        auto &view = Inventory::instance().setup;
        QCOMPARE(view["normal"].toInt(), 4);
        QCOMPARE(view["sleep"].toInt(), 17);
        QCOMPARE(view["limit"].toInt(), 18);
        QCOMPARE(view["choices"].toList().size(), 1);
        auto *form = vm->mainUi()->findChild<QObject *>("swapSettings");
        QVERIFY(form);
        auto *tabs = form->findChild<QObject *>("swapTabs");
        QVERIFY(tabs);
        auto *size = form->findChild<QQuickItem *>("swapSize");
        QVERIFY(size && !size->isEnabled());
        auto *sleepForm = hib->mainUi()->findChild<QObject *>("sleepSettings");
        QVERIFY(sleepForm && sleepForm->property("canToggle").toBool());
        tabs->setProperty("currentIndex", 2);
        QVERIFY(size->isEnabled() && form->property("headerChecked").toBool());
        QVERIFY(!form->property("changed").toBool() && !vm->needsSave());
        auto *action = vm->mainUi()->findChild<QObject *>("enableAction");
        QVERIFY(action);
        auto *component = action->property("displayComponent").value<QQmlComponent *>();
        QVERIFY(component);
        QScopedPointer<QObject> toggle(component->create(component->creationContext()));
        QVERIFY(toggle && toggle->property("checked").toBool());
        QVERIFY(QMetaObject::invokeMethod(action, "trigger"));
        QVERIFY(!size->isEnabled() && !toggle->property("checked").toBool());
        tabs->setProperty("currentIndex", 0);
        tabs->setProperty("currentIndex", 2);
        QVERIFY(!size->isEnabled() && !form->property("changed").toBool());
        for (bool useSwitch : {false, true}) {
            tabs->setProperty("currentIndex", 0);
            QVERIFY(QMetaObject::invokeMethod(action, "trigger"));
            QVERIFY(form->property("cache").toBool() && form->property("atBoot").toBool());
            tabs->setProperty("currentIndex", 2);
            if (useSwitch) {
                QVERIFY(toggle->property("checked").toBool());
                toggle->setProperty("checked", false);
                QVERIFY(QMetaObject::invokeMethod(toggle.data(), "toggled"));
            } else {
                QVERIFY(QMetaObject::invokeMethod(action, "trigger"));
            }
            QVERIFY(!form->property("cache").toBool() && !form->property("atBoot").toBool());
            QVERIFY(!size->isEnabled() && !form->property("changed").toBool() && !vm->needsSave());
        }
        auto *area = form->findChild<QObject *>("swapArea");
        QVERIFY(area && QMetaObject::invokeMethod(area, "activated", Q_ARG(int, 0)));
        QVERIFY(size->isEnabled() && form->property("enabledNow").toBool());
        QVERIFY(labels(vm->mainUi()).join('|').contains("Create /fixture.swap (4 GiB)"));
        toggle->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(toggle.data(), "toggled"));
        QVERIFY(!size->isEnabled() && !form->property("changed").toBool());
        vm->load();
        QVERIFY(size->isEnabled() && !form->property("changed").toBool());
        size->setProperty("value", 5);
        QVERIFY(QMetaObject::invokeMethod(size, "valueModified"));
        QVERIFY(form->property("enabledNow").toBool() && form->property("changed").toBool());
        QVERIFY(labels(vm->mainUi()).join('|').contains("Create /fixture.swap (5 GiB)"));
        vm->load();
        auto *priority = form->findChild<QQuickItem *>("swapPriority");
        QVERIFY(priority && priority->isEnabled());
        priority->setProperty("value", 10);
        QVERIFY(QMetaObject::invokeMethod(priority, "valueModified"));
        QVERIFY(form->property("changed").toBool() && !form->property("atBoot").toBool());
        tabs->setProperty("currentIndex", 0);
        refresh();
        QVERIFY(!form->property("changed").toBool() && !size->isEnabled());
        vm->defaults();
        QVERIFY(size->isEnabled());
        QVERIFY(form->property("enabledNow").toBool());
        QVERIFY(form->property("cache").toBool());
        QVERIFY(form->property("atBoot").toBool());
        QVERIFY(form->property("linked").toBool());
        form->setProperty("priority", 13);
        QCOMPARE(form->property("startupPriority").toInt(), 13);
        QCOMPARE(form->property("sizeGiB").toInt(), 4);
        tabs->setProperty("currentIndex", 1);
        QVERIFY(!labels(vm->mainUi()).join('|').contains("No unallocated space"));
        const auto rows = cards(vm->mainUi(), "swapMethod");
        QCOMPARE(rows.size(), 7);
        rows.at(3)->setProperty("checked", true);
        QVERIFY(labels(vm->mainUi()).join('|').contains("No unallocated space"));
        tabs->setProperty("currentIndex", 2);
        QVERIFY(form->property("enabledNow").toBool());
        form->setProperty("sizeGiB", 19);
        QVERIFY(form->property("issue").toString().contains("18 GiB"));
        QCOMPARE(vm->needsSave(), vm->property("installed").toBool());
        vm->load();
        QVERIFY(!form->property("changed").toBool());
        vm->defaults();
        QVERIFY(form->property("atBoot").toBool());
        QVERIFY(form->property("cache").toBool());
        vm->load();
        tabs->setProperty("currentIndex", 0);
        const auto singleDisk = e.blocks.text;
        e.blocks.text.chop(2);
        e.blocks.text += R"(,{"name":"/dev/vdb","maj:min":"8:16","type":"disk","fstype":null,"pttype":"gpt","size":4294967296}]})";
        refresh();
        QVERIFY(view["methods"].toList().at(3).toMap()["detail"].toString().contains("Space detected"));
        e.blocks.text = singleDisk;
        e.blocks.text.replace("21472739328", "10737418240");
        e.freeBytes = 2LL << 30;
        refresh();
        QVERIFY(view["choices"].toList().isEmpty());
        QVERIFY(view["methods"].toList().at(3).toMap()["detail"].toString().contains("Space detected"));
        e.freeBytes = -1;
        refresh();
        QCOMPARE(view["limit"].toInt(), 0);
        QVERIFY(!canStopSwap(512LL << 20, 1));
        QVERIFY(canStopSwap(1LL << 30, 512LL << 20));
        QVERIFY(!canStopSwap(-1, 0));

        e.freeBytes = 20LL << 30;
        e.newPath = "/var/pse.swap";
        e.newBacking = "/dev/mapper/safe";
        e.blocks.text = devices;
        e.blocks.text.replace(R"("fstype":"LVM2_member")", R"("fstype":"ext4","uuid":"private","mountpoints":["/var"])");
        refresh();
        QVERIFY(view["choices"].toList().last().toMap()["create"].toBool());
        QVERIFY(!sleepForm->property("canToggle").toBool() && sleepForm->property("area").isNull());
        e.blocks.text.replace(R"(["/var"])", R"(["/","/var"])");
        refresh();
        QVERIFY(sleepForm->property("canToggle").toBool());
        e.blocks.text.replace("private", "root-id");
        refresh();
        QVERIFY(!sleepForm->property("canToggle").toBool());
        e.newBacking.clear();
        refresh();
        QVERIFY(!sleepForm->property("canToggle").toBool());
    }

    void swapOwnership()
    {
        auto &e = source.data;
        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/vda1","maj:min":"8:1","type":"part","fstype":"swap","uuid":"first","label":"same"},
            {"name":"/dev/vda2","maj:min":"8:2","type":"part","fstype":"swap","uuid":"second","label":"same"}]})";
        e.fstabBytes = "LABEL=same none swap defaults 0 0\n";
        e.fstab.text = QString::fromUtf8(e.fstabBytes);
        refresh();
        auto &view = Inventory::instance().setup;
        QVERIFY(view["choices"].toList().isEmpty());
        e.blocks.text.replace("\"second\",\"label\":\"same\"", "\"second\",\"label\":\"other\"");
        refresh();
        e.sleepError = "Unavailable";
        refresh();
        const auto stamp = view["choices"].toList().first().toMap()["stamp"];
        e.sleepError = "Nicht verfügbar";
        refresh();
        QCOMPARE(view["choices"].toList().first().toMap()["stamp"], stamp);
        e.sleepError.clear();
        refresh();
        QCOMPARE(view["choices"].toList().first().toMap()["stamp"], stamp);
        const auto original = view["choices"].toList().first().toMap();
        QVERIFY(original["boot"].toBool());
        e.blocks.text.replace("\"first\",\"label\":\"same\"", "\"first\",\"label\":\"away\"");
        e.blocks.text.replace("\"second\",\"label\":\"other\"", "\"second\",\"label\":\"same\"");
        refresh();
        const auto moved = view["choices"].toList().first().toMap();
        QVERIFY(!moved["boot"].toBool());
        QCOMPARE(view["selected"].toInt(), 1);
        QVERIFY(original["stamp"] != moved["stamp"]);
        e.zramManaged = true;
        refresh();
        QVERIFY(view["zram"].toBool());
        QVERIFY(view["choices"].toList().first().toMap()["stamp"] != moved["stamp"]);
        vm->defaults();
        QVERIFY(!vm->mainUi()->findChild<QObject *>("swapSettings")->property("enabledNow").toBool());
        e.zramManaged = false;
        e.units << Unit{"/etc/systemd/system/dev-zram0.swap", {"[Swap]\nWhat=/dev/zram0", {}}};
        e.wantedUnits << "dev-zram0.swap";
        refresh();
        QVERIFY(view["zram"].toBool());
        QVERIFY(!view["active"].toBool());
        vm->defaults();
        QVERIFY(!vm->mainUi()->findChild<QObject *>("swapSettings")->property("enabledNow").toBool());
        e.units.clear();
        e.wantedUnits.clear();
        e.fstabBytes = "UUID=first none swap defaults 0 0\n";
        e.fstab.text = QString::fromUtf8(e.fstabBytes);
        e.initResume.text = "   # RESUME=UUID=first";
        e.grub.text = "# GRUB_CMDLINE_LINUX=resume=UUID=second";
        refresh();
        QCOMPARE(view["choices"].toList().size(), 2);
        QVERIFY(!view["choices"].toList().first().toMap()["guarded"].toBool());
        e.grub.error = "Permission denied";
        refresh();
        QVERIFY(view["block"].toString().contains("Permission denied"));
        e.grub.error.clear();
        e.commandLine.text = "quiet other=\"resume=UUID=first\"";
        e.kernelCmdline.text = "# resume=UUID=first\nquiet -- unrelated";
        e.grub.text = "GRUB_CMDLINE_LINUX=resume=UUID=first\nGRUB_CMDLINE_LINUX=quiet";
        refresh();
        QVERIFY(!view["choices"].toList().first().toMap()["guarded"].toBool());
        e.kernelCmdline.text = "quiet -- resume=UUID=second";
        refresh();
        QVERIFY(view["choices"].toList().first().toMap()["guarded"].toBool());
        e.kernelCmdline.text.clear();
        e.grub.text = "GRUB_CMDLINE_LINUX=$bootargs";
        refresh();
        QVERIFY(view["choices"].toList().first().toMap()["guarded"].toBool());
        e.grub.text.clear();
        e.commandLine.text = "# resume=UUID=first";
        refresh();
        QVERIFY(view["choices"].toList().first().toMap()["guarded"].toBool());
        e.swaps.text = "Filename Type Size Used Priority\n/dev/vda1 partition 1024 0 1\n/dev/vda2 partition 1024 0 2\n";
        refresh();
        QVERIFY(vm->mainUi()->findChild<QObject *>("swapSettings")->property("manual").toBool());
        e.unitErrors << "swap override";
        refresh();
        QVERIFY(!view["block"].toString().isEmpty());
    }

    void zswapStartup()
    {
        const Reading service{"LoadState=loaded\nActiveState=active\nUnitFileState=static\nNeedDaemonReload=no\n"
                              "ExecStart={ path=systemd-tmpfiles ; argv[]=systemd-tmpfiles --create --remove --boot --exclude-prefix=/dev ; }", {}};
        const auto writer = "w! " + zswapParameter + " - - - - ";
        const auto vendor = "# /usr/lib/tmpfiles.d/10-compression.conf\n" + writer;
        auto rule = zswapBoot(0, {vendor + "on", {}}, service);
        QCOMPARE(rule.value, 1);
        QVERIFY(rule.stamp.isEmpty() && rule.error.contains("Another startup rule"));
        const auto runtime = zswapBoot(0, {QString(vendor).replace("/usr/lib/", "/run/") + "on", {}}, service);
        QCOMPARE(runtime.value, -2);
        QVERIFY(runtime.stamp.isEmpty() && runtime.error.contains("temporary"));
        rule = zswapBoot(1, {vendor + "N", {}}, service);
        QCOMPARE(rule.value, 0);
        const auto unrelated = QString("w /sys/module/zswap/parameters/compressor - - - - lzo");
        QCOMPARE(zswapBoot(1, {vendor + "1\n" + unrelated, {}}, service).value, 1);
        const auto escaped = QStringLiteral(R"(w /run/example\x20file - - - - value)");
        QCOMPARE(zswapBoot(1, {vendor + "1\n" + escaped, {}}, service).value, 1);
        const auto withModule = [&](const QString &module) {
            const auto line = QString("w /sys/module/%1/parameters/enabled - - - - 1").arg(module);
            return zswapBoot(1, {vendor + "1\n" + line, {}}, service).value;
        };
        QCOMPARE(withModule("{foo,bar}"), 1);
        QCOMPARE(withModule(R"({foo,\x62ar})"), 1);
        QCOMPARE(withModule("{foo,{zswap,bar}}"), -2);
        QCOMPARE(withModule("{foo,z*}"), -2);
        QCOMPARE(withModule(R"({foo,\x7aswap})"), -2);
        QCOMPARE(withModule("'[x ]'swap"), 1);
        QCOMPARE(withModule("'[z ]'swap"), -2);
        for (const auto &extra : {writer + "0", QString("w- \"/sys/module/zswap/parameters/enabled\" - - - - 1"),
                                  QStringLiteral(R"(w! "/sys/module/[z ]swap/parameters/enabled" - - - - 0)"),
                                  QStringLiteral(R"(w! /sys/module/zswap/parameters/enable\x64 - - - - 0)"),
                                  QString("w! /sys/module/zswap/parameters/enable{d,x} - - - - 0"),
                                  QString("w! '/sys/module/zswap/parameters/enable[d]' - - - - 0")}) {
            const auto conflict = zswapBoot(1, {vendor + "1\n" + unrelated + "\n" + extra, {}}, service);
            QCOMPARE(conflict.value, -2);
            QVERIFY(conflict.stamp.isEmpty() && conflict.error.contains("conflicting"));
        }
        rule = zswapBoot(1, {vendor + "1\n" + writer + "1\n" + writer + "0", {}}, service);
        QVERIFY(rule.stamp.isEmpty() && rule.error.contains("conflicting"));
        for (const auto &unit : {QString(), QString(service.text).replace("static", "masked"),
                                 QString(service.text).replace("--boot", "-E"), QString(service.text).replace("active", "inactive")}) {
            const auto blocked = zswapBoot(1, {vendor + "0", {}}, {unit, {}});
            QCOMPARE(blocked.value, 0);
            QVERIFY(blocked.stamp.isEmpty() && blocked.error.contains("systemd-tmpfiles-setup.service"));
        }
        rule = zswapBoot(1, {{}, "Permission denied"}, service);
        QVERIFY(rule.stamp.isEmpty() && rule.error == "Permission denied");
        QCOMPARE(rule.value, -2);
        const QByteArray row = "w! /sys/module/zswap/parameters/enabled - - - - 1\n";
        QCOMPARE(rule.updated(1), "# Plasma System Extensions\n" + row);
        rule.line = 0;
        rule.value = -1;
        QCOMPARE(rule.updated(1), row);
        rule.value = 1;
        rule.original = row;
        QVERIFY(rule.updated(-1).isEmpty());
        rule.original = "# untouched\r\n\tw /sys/module/zswap/parameters/enabled - - - - invalid \r\nd /run/keep 0755";
        rule.line = 1;
        QCOMPARE(rule.updated(0), QByteArray(rule.original).replace("invalid", "0"));
        QCOMPARE(rule.updated(-1), QByteArray("# untouched\r\nd /run/keep 0755"));
        rule.original = rule.updated(-1);
        rule.line = 0;
        rule.value = -1;
        QCOMPARE(rule.updated(1), row + rule.original);

        auto &e = source.data;
        const auto blocks = e.blocks.text;
        e.blocks.text = R"({"blockdevices":[]})";
        e.commandLine.text = R"(zswap.enabled=1 x="other zswap.enabled=1" zswap.enabled="0" -- zswap.enabled=1)";
        QCOMPARE(e.zswapOption(), "zswap.enabled=0");
        e.compression = 1;
        e.zswap.stamp = "current";
        e.zswap.original = "SENTINEL";
        refresh();
        auto *root = vm->mainUi();
        auto *form = root->findChild<QObject *>("swapSettings");
        auto *tabs = root->findChild<QObject *>("swapTabs");
        auto *now = root->findChild<QQuickItem *>("zswapNow");
        auto *boot = root->findChild<QQuickItem *>("zswapBoot");
        QVERIFY(form && tabs && now && boot);
        auto &view = Inventory::instance().setup;
        QVERIFY(view["choices"].toList().isEmpty());
        QVERIFY(!QJsonDocument::fromVariant(view).toJson().contains("SENTINEL"));
        QVERIFY(view["methods"].toList().at(6).toMap()["detail"].toString().contains("zswap.enabled=0"));
        tabs->setProperty("currentIndex", 2);
        QVERIFY(now->isVisible() && now->isEnabled() && now->property("checked").toBool());
        QVERIFY(boot->isVisible() && boot->isEnabled());
        QCOMPARE(boot->property("displayText").toString(), "System default");
        QVERIFY(!form->property("changed").toBool());
        auto select = [&](int index) {
            QVERIFY(QMetaObject::invokeMethod(boot, "activated", Q_ARG(int, index)));
        };
        select(2);
        QVERIFY(form->property("cacheOnly").toBool() && form->property("issue").toString().isEmpty());
        QVERIFY(labels(root).contains("Disable zswap at startup."));
        QVERIFY(now->property("checked").toBool() && !form->property("liveChanged").toBool());
        tabs->setProperty("currentIndex", 0);
        QVERIFY(labels(root).contains("Disable zswap at startup."));
        vm->load();
        tabs->setProperty("currentIndex", 2);
        QCOMPARE(boot->property("displayText").toString(), "System default");
        tabs->setProperty("currentIndex", 0);
        e.zswap.value = 0;
        e.fstab.error = "Permission denied";
        refresh();
        tabs->setProperty("currentIndex", 2);
        QCOMPARE(boot->property("displayText").toString(), "Off");
        select(1);
        QVERIFY(form->property("cacheOnly").toBool() && form->property("issue").toString().isEmpty());
        e.fstab.error.clear();
        e.blocks.text = blocks;
        e.fstabBytes = "UUID=swap-id none swap pri=bad 0 0\n";
        e.fstab.text = e.fstabBytes;
        e.newPath = "/fixture.swap";
        e.newBacking = "/dev/vda1";
        e.freeBytes = 20LL << 30;
        e.rootFs = "ext4";
        tabs->setProperty("currentIndex", 0);
        refresh();
        tabs->setProperty("currentIndex", 2);
        QVERIFY(form->property("issue").toString().contains("invalid swap priority"));
        select(0);
        QVERIFY(form->property("cacheOnly").toBool() && form->property("issue").toString().isEmpty());
        now->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(now, "toggled"));
        auto *area = root->findChild<QObject *>("swapArea");
        const int last = view["choices"].toList().size() - 1;
        QVERIFY(area && last > 0 && QMetaObject::invokeMethod(area, "activated", Q_ARG(int, last)));
        QVERIFY(form->property("creating").toBool() && form->property("areaChanged").toBool());
        QVERIFY(labels(root).join('|').contains("Create /fixture.swap"));
        QVERIFY(labels(root).contains("Disable zswap until restart."));
        QVERIFY(labels(root).contains("Use the system default for zswap at startup."));
        vm->defaults();
        QCOMPARE(boot->property("displayText").toString(), "Off");
        QVERIFY(!form->property("bootChanged").toBool());
        tabs->setProperty("currentIndex", 0);
        e.zswap.value = -2;
        refresh();
        tabs->setProperty("currentIndex", 2);
        QVERIFY(boot->isEnabled() && labels(root).join('|').contains("startup value is invalid"));
        select(1);
        QVERIFY(form->property("cacheOnly").toBool() && labels(root).contains("Enable zswap at startup."));
        tabs->setProperty("currentIndex", 0);
        e.zswap.stamp.clear();
        e.zswap.error = "Permission denied";
        refresh();
        tabs->setProperty("currentIndex", 2);
        QVERIFY(!boot->isEnabled() && now->isEnabled() && labels(root).contains("Permission denied"));
        tabs->setProperty("currentIndex", 0);
        e.compression = -1;
        e.compressionError = "Unavailable";
        refresh();
        QCOMPARE(view["methods"].toList().at(6).toMap()["available"], false);
        e.compressionError = "Permission denied";
        refresh();
        QVERIFY(!view["methods"].toList().at(6).toMap()["available"].isValid());
    }

    void swapStartup()
    {
        auto &e = source.data;
        e.fstabBytes = "# keep\n UUID=swap-id\tnone swap sw,noauto,pri=8  0 0 # keep\n";
        e.fstab.text = QString::fromUtf8(e.fstabBytes);
        e.commandLine.text = "resume=UUID=swap-id";
        e.swaps.text += "/dev/zram0 partition 1024 0 50\n";
        Snapshot s;
        scan(s, source);
        auto setup = swapSetup(s);
        QVERIFY(setup.view["zram"].toBool());
        refresh();
        auto *overview = vm->mainUi()->findChild<QObject *>("swapSettings");
        QVERIFY(overview->property("headerChecked").toBool());
        QVERIFY(!overview->property("enabledNow").toBool());
        QCOMPARE(setup.targets.size(), 2);
        auto find = [](const Setup &setup) {
            for (const auto &t : setup.targets)
                if (t.spec == "UUID=swap-id")
                    return t;
            return Target{};
        };
        auto t = find(setup);
        QCOMPARE(t.path, "/dev/vda2");
        QVERIFY(t.protectedResume);
        QVERIFY(!t.boot);
        QCOMPARE(t.priority, 8);
        QCOMPARE(startupTable(setup, t, false, 8), e.fstabBytes);
        auto next = startupTable(setup, t, true, 7);
        QCOMPARE(next, QByteArray("# keep\n UUID=swap-id\tnone swap sw,pri=7  0 0 # keep\n"));
        for (int value : {-1, -2}) {
            e.fstabBytes = QByteArray(next).replace("pri=7", "pri=" + QByteArray::number(value));
            e.fstab.text = QString::fromUtf8(e.fstabBytes);
            Snapshot probe;
            scan(probe, source);
            auto automatic = find(swapSetup(probe));
            QCOMPARE(automatic.path, "/dev/vda2");
            QCOMPARE(automatic.invalidPriority, value < -1);
            QCOMPARE(automatic.bootPriority, -1);
            QCOMPARE(startupTable(swapSetup(probe), automatic, true, 7), next);
            if (automatic.invalidPriority) {
                e.fstabBytes.replace("pri=-2", "pri=40000,noauto");
                e.fstab.text = QString::fromUtf8(e.fstabBytes);
                Snapshot manual;
                scan(manual, source);
                const auto plan = swapSetup(manual);
                const auto target = find(plan);
                QVERIFY(target.invalidPriority && !target.boot);
                refresh();
                auto *editor = vm->mainUi()->findChild<QObject *>("swapSettings");
                editor->findChild<QObject *>("swapTabs")->setProperty("currentIndex", 2);
                editor->setProperty("repairPriority", true);
                auto *input = editor->findChild<QQuickItem *>("startupPriorityEditor");
                QVERIFY(input && input->isEnabled());
                input->setProperty("value", 7);
                QVERIFY(QMetaObject::invokeMethod(input, "valueModified"));
                QCOMPARE(editor->property("startupPriority").toInt(), 7);
                QVERIFY(!editor->property("enabledNow").toBool());
                editor->setProperty("enabledNow", true);
                QCOMPARE(editor->property("startupPriority").toInt(), 7);
                QVERIFY(!editor->property("linked").toBool());
                editor->findChild<QObject *>("swapTabs")->setProperty("currentIndex", 0);
                QCOMPARE(startupTable(plan, target, false, 7), QByteArray(next).replace("pri=7", "noauto,pri=7"));
            }
        }
        e.fstabBytes = next;
        e.fstab.text = QString::fromUtf8(next);
        Snapshot fresh;
        scan(fresh, source);
        setup = swapSetup(fresh);
        auto changed = find(setup);
        QVERIFY(changed.boot);
        QVERIFY(changed.stamp != t.stamp);
        QCOMPARE(startupTable(setup, changed, true, 7), next);
        e.swaps.text = "Filename Type Size Used Priority\n/dev/vda2 partition 1024 0 3\n";
        e.compression = 0;
        refresh();
        auto *form = vm->mainUi()->findChild<QObject *>("swapSettings");
        QVERIFY(form);
        form->setProperty("cache", true);
        QCOMPARE(form->property("startupPriority").toInt(), 7);
        QVERIFY(labels(vm->mainUi()).contains("Enable zswap until restart."));
        QVERIFY(!labels(vm->mainUi()).join('|').contains("Current priority 3 · Startup priority 7"));
        QVERIFY(form->property("cacheOnly").toBool() && !form->property("restart").toBool());
        form->setProperty("bootPriority", 8);
        QVERIFY(labels(vm->mainUi()).join('|').contains("Current priority 3 · Startup priority 8"));
        QVERIFY(!form->property("linked").toBool());
        vm->load();
        auto *link = form->findChild<QObject *>("linkPriorities");
        QVERIFY(link);
        for (bool checked : {true, false}) {
            link->setProperty("checked", checked);
            QVERIFY(QMetaObject::invokeMethod(link, "toggled"));
            QCOMPARE(form->property("startupPriority").toInt(), checked ? 3 : 7);
        }
        QVERIFY(!form->property("changed").toBool());
        form->setProperty("bootPriority", 3);
        QVERIFY(form->property("changed").toBool());
        QVERIFY(!form->property("restart").toBool());
        QCOMPARE(form->property("startupPriority").toInt(), 3);
        changed.priority = 3;
        QCOMPARE(startupTable(setup, changed, true, 3), QByteArray(next).replace("pri=7", "pri=3"));
        vm->load();
        form->setProperty("priority", 6);
        QCOMPARE(form->property("startupPriority").toInt(), 7);
        QVERIFY(form->property("restart").toBool());
        QCOMPARE(startupTable(setup, changed, true, 7), next);
        vm->load();
        e.fstabBytes = QByteArray(next).replace("pri=7", "noauto,pri=7");
        e.fstab.text = QString::fromUtf8(e.fstabBytes);
        refresh();
        QVERIFY(!form->property("atBoot").toBool());
        QVERIFY(!form->property("linked").toBool());
        form->setProperty("atBoot", true);
        QCOMPARE(form->property("startupPriority").toInt(), 7);
        vm->load();
        e.fstabBytes += next;
        Snapshot duplicate;
        scan(duplicate, source);
        QVERIFY(find(swapSetup(duplicate)).path.isEmpty());
    }

    void empty()
    {
        source.data.blocks.text = R"({"blockdevices":[]})";
        refresh();
        QVERIFY(memory.contains("No active swap"));
        QVERIFY(sleep.contains("Blocked"));
        QVERIFY(volumes.contains("No encrypted volumes detected"));
        QVERIFY(hardware.contains("No TPM detected"));
        QVERIFY(sleep.contains("challenge") && sleep.contains("Hibernation requires authorization."));
        QVERIFY(!sleep.contains("Target matches"));
        source.data.swaps.text = "Filename";
        refresh();
        for (const auto &page : {memory, sleep})
            QVERIFY(page.contains("/proc/swaps — Unknown format"));
        QVERIFY(!memory.contains("No active swap") && !sleep.contains("Blocked"));
    }

    void mixed()
    {
        auto &e = source.data;
        e.memory.text = "MemTotal: 8192 kB\nMemAvailable: 5120 kB\nSwapTotal: 4096 kB\nSwapFree: 3072 kB";
        e.swaps.text += "/dev/vda2 partition 2048 1024 42\n/dev/dm-1 partition 2048 0 -3\n";
        e.fstab.text = "UUID=swap-id none swap noauto,pri=30 0 0\n/dev/disk/by-uuid/swap-id none swap noauto,pri=30 0 0\n"
                       "UUID=missing none swap defaults 0 0";
        e.units << Unit{"/etc/systemd/system/dev-mapper-vg\\x2dswap.swap",
                        {"[Swap]\nWhat=/dev/mapper/vg-swap\nPriority=9\nOptions=pri=10", {}}};
        e.wantedUnits << "dev-mapper-vg\\x2dswap.swap";
        e.commandLine.text += " resume=UUID=lv-id";
        refresh();
        QCOMPARE(memory.count("Active"), 2);
        QCOMPARE(memory.count("Inactive"), 1);
        QCOMPARE(memory.count("UUID=swap-id"), 1);
        QCOMPARE(memory.count("UUID=lv-id"), 1);
        QVERIFY(memory.contains("UUID=missing"));
        QVERIFY(memory.contains("42") && memory.contains("-3"));
        QVERIFY(memory.contains("fstab, manual (noauto), priority 30"));
        QVERIFY(memory.join(' ').contains("(requested by another unit), priority 10"));
        QVERIFY(memory.contains("Logical volume"));
        QVERIFY(memory.join(' ').contains("persistent key configured"));
        QVERIFY(memory.join(' ').contains("Device missing"));
        QVERIFY(sleep.contains("Target matches"));
        QCOMPARE(sleep.value(sleep.indexOf("Swap area") + 1), "/dev/mapper/vg-swap");
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/vda2", "Capacity"), "2.00 MiB");
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Capacity"), "2.00 MiB");
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Resume role"), "Target matches");
        }
        QVERIFY(!sleep.contains("4.00 MiB"));
        QVERIFY(memory.contains("8.00 MiB") && memory.contains("5.00 MiB") && memory.contains("4.00 MiB"));
        QCOMPARE(memory.count("1.00 MiB"), 2);
        const auto originalFstab = e.fstab.text;
        e.fstab.text += "\n/dev//vda2 none swap pri=28\n/dev/./disk//by-uuid/swap-id none swap pri=29";
        refresh();
        const auto startup = field(memory, "/dev/vda2", "Configuration");
        QVERIFY(startup.contains("priority 28") && startup.contains("priority 29"));
        QCOMPARE(memory.count("Inactive"), 1);
        QCOMPARE(sleep.count("Inactive"), 1);
        e.fstab.text = originalFstab;
        e.units.first().path.replace("/etc/", "/usr/lib/");
        e.units.prepend(Unit{"/run/systemd/system/dev-mapper-vg\\x2dswap.swap",
                             {"[Swap]\nWhat=/dev/mapper/vg-swap\nPriority=19", {}}});
        refresh();
        const auto configuration = field(memory, "/dev/mapper/vg-swap", "Configuration");
        QVERIFY(configuration.contains("(temporary), priority 19"));
        QVERIFY(configuration.contains("(requested by another unit), priority 10"));
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Current priority"), "-3");
        e.units.removeFirst();
        e.units.append(Unit{R"(/etc/systemd/system/dev-disk-by\x2duuid-swap\x2did.swap)",
                            {"[Swap]\nWhat=UUID=swap-id\nPriority=37", {}}});
        e.wantedUnits << e.units.last().path.section('/', -1);
        refresh();
        QVERIFY(field(memory, "/dev/vda2", "Configuration").contains("(requested by another unit), priority 37"));
        e.units.last().contents.text.replace("swap-id", "other");
        refresh();
        QVERIFY(memory.join(' ').contains("Cannot identify the swap area"));
        QVERIFY(!field(memory, "/dev/vda2", "Configuration").contains("priority 37"));
        e.units.removeLast();
        e.wantedUnits.removeLast();
        const auto complete = e.blocks.text;
        e.blocks.text.replace("\"uuid\":\"btrfs-id\"", "\"uuid\":\"swap-id\"");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "Unknown");
        QCOMPARE(field(memory, "UUID=swap-id", "Activity"), "Unknown");
        QCOMPARE(field(memory, "UUID=swap-id", "Configuration"), "fstab, manual (noauto), priority 30");
        e.blocks.text = complete;
        e.blocks.text.replace("\"uuid\":\"swap-id\"", "\"uuid\":null");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "Unknown");
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/vda2", "Activity"), "Active");
            QCOMPARE(field(page, "UUID=swap-id", "Activity"), "Unknown");
            QCOMPARE(field(page, "/dev/disk/by-uuid/swap-id", "Activity"), "Unknown");
        }
        e.blocks.text = complete;
        e.blocks.text.replace("\"uuid\":\"swap-id\"", "\"uuid\":\"swap-id\",\"label\":\"Swap Disk\"");
        e.fstab.text += "\nLABEL=\"Swap\\040Disk\" none swap noauto,pri=30\nPARTUUID='part-id' none swap noauto,pri=30";
        refresh();
        QCOMPARE(memory.count("Inactive"), 1);
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, manual (noauto), priority 30");
        e.fstab.text.replace("noauto", "noauto,auto");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, at startup, priority 30");
        e.fstab.text.replace("noauto,auto", "auto,noauto");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, manual (noauto), priority 30");
        e.swaps.text = "Filename Type Size Used Priority\n/dev/vda2 partition 3072 1024 42\n/dev/dm-1 partition 1024 0 -3\n";
        refresh();
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/vda2", "Capacity"), "3.00 MiB");
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Capacity"), "1.00 MiB");
        }
        QVERIFY(!sleep.contains("4.00 MiB"));
        QVERIFY(sleep.join(' ').contains("Plaintext swap"));
        const auto devices = QJsonDocument::fromJson(e.blocks.text.toUtf8()).object()["blockdevices"].toArray();
        const auto lv = devices[3].toObject()["children"].toArray().first().toObject()["children"].toArray();
        QJsonObject plain{{"name", "/dev/vdc1"}, {"maj:min", "8:33"}, {"type", "part"}, {"fstype", QJsonValue::Null}, {"children", lv}};
        for (bool first : {true, false}) {
            auto mixed = devices;
            mixed.insert(first ? 0 : mixed.size(), plain);
            e.blocks.text = QJsonDocument(QJsonObject{{"blockdevices", mixed}}).toJson();
            refresh();
            for (const auto &page : {memory, sleep, volumes})
                QCOMPARE(field(page, "/dev/mapper/vg-swap", "Encryption"), "Unknown");
            QVERIFY(sleep.join(' ').contains("Some backing devices may be unencrypted"));
            QVERIFY(sleep.join(' ').contains("Plaintext swap"));
        }
        QJsonObject second{{"name", "/dev/vdd1"}, {"maj:min", "8:49"}, {"type", "part"}, {"fstype", QJsonValue::Null}, {"children", lv}};
        e.blocks.text = QJsonDocument(QJsonObject{{"blockdevices", QJsonArray{plain, second}}}).toJson();
        refresh();
        QVERIFY(!volumes.contains("/dev/mapper/vg-swap"));
        for (const auto &page : {memory, sleep})
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Encryption"), "No encryption detected");
        QVERIFY(!sleep.join(' ').contains("Some backing devices may be unencrypted"));
        QJsonObject raid{{"name", "/dev/md0"}, {"maj:min", "9:0"}, {"type", "raid1"}, {"fstype", QJsonValue::Null}, {"children", lv}};
        plain["children"] = QJsonArray{raid};
        for (bool encrypted : {false, true}) {
            QJsonObject member{{"name", "/dev/dm-2"}, {"maj:min", "253:2"}, {"type", encrypted ? "crypt" : "lvm"},
                               {"fstype", QJsonValue::Null}, {"children", QJsonArray{raid}}};
            e.blocks.text = QJsonDocument(QJsonObject{{"blockdevices", QJsonArray{plain, member, second}}}).toJson();
            refresh();
            QCOMPARE(volumes.contains("/dev/mapper/vg-swap"), encrypted);
            for (const auto &page : {memory, sleep})
                QCOMPARE(field(page, "/dev/mapper/vg-swap", "Encryption"), encrypted ? "Unknown" : "No encryption detected");
        }
        e.blocks.text = QJsonDocument(QJsonObject{{"blockdevices", devices}}).toJson();
        e.wantedUnits.clear();
        e.fstab.text.replace("noauto", "auto");
        e.crypttab.text.clear();
        refresh();
        QVERIFY(memory.join(' ').contains("startup unknown"));
        QVERIFY(memory.contains("fstab, at startup, priority 30"));
        QVERIFY(memory.join(' ').contains("key lifetime unknown"));
        e.units.first().contents.text.replace("Priority=9\nOptions=pri=10", "Priority=-1");
        e.fstab.text.replace("pri=30", "pri=-2");
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Configuration").endsWith("priority automatic"));
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Current priority"), "-3");
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, at startup, priority Invalid");
        e.units.first().contents.text = "[Swap]\nWhat=/dev/mapper/vg-swap\nPriority=20\nOptions=pri=10,pri=20";
        e.fstab.text.replace("pri=-2", "pri=,pri=20");
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Configuration").endsWith("priority 10"));
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, at startup, priority Invalid");
        e.units.first().contents.text.replace("pri=10,pri=20", "pri=SENTINEL");
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Configuration").endsWith("priority Invalid"));
        e.units.first().contents.text = "[Swap]\nWhat=\\\n # comment\n /dev/mapper/vg-swap\nOptions=\\\n; comment\n pri=100";
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Configuration").endsWith("priority 100"));
        QCOMPARE(memory.count("Inactive"), 1);
        e.swaps.text += "/swap#1 file 1024 0 -4\n";
        e.fstab.text += "\n# /ignored none swap defaults\n/swap#1 none swap pri=7 0 0 # SENTINEL";
        refresh();
        QCOMPARE(field(memory, "/swap#1", "Configuration"), "fstab, at startup, priority 7");
        QVERIFY(!memory.contains("/ignored"));
        e.swaps.text += "/swap%file file 1024 0 -6\n";
        e.units << Unit{"/etc/systemd/system/swap\\x25file.swap", {"[Swap]\nWhat=/swap%%file", {}}};
        e.wantedUnits << "swap\\x25file.swap";
        refresh();
        QVERIFY(field(memory, "/swap%file", "Configuration").contains("(requested by another unit)"));
        QVERIFY(!memory.contains("/swap%%file") && !sleep.contains("/swap%%file"));
        e.units.last().contents.text = "[Swap]\nWhat=/swap%%%H";
        refresh();
        QVERIFY(!memory.contains("/swap%%%H") && memory.join(' ').contains("Cannot identify the swap area"));
        e.units.last().contents.text = "[Swap]\nWhat=/swap#1";
        refresh();
        QVERIFY(!field(memory, "/swap#1", "Configuration").contains("(requested by another unit)"));
        QVERIFY(memory.join(' ').contains("Cannot identify the swap area"));
        e.units.last().contents.text = "[Swap]\nPriority=47";
        refresh();
        QVERIFY(field(memory, "/swap%file", "Configuration").endsWith("priority 47"));
        e.units.removeLast();
        e.wantedUnits.removeLast();
        // Use a known path format for the literal fstab, /proc/swaps and unit records.
        QTemporaryDir dir("/tmp/pseXXXXXX");
        QVERIFY(dir.isValid());
        const auto blockLink = dir.filePath("swapdevice");
        QVERIFY(QFile::link("/dev/null", blockLink));
        e.blocks.text = complete;
        e.blocks.text.replace("\"kname\":\"/dev/vda2\"", "\"kname\":\"/dev/null\"");
        e.fstab.text = blockLink + " none swap pri=25";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Configuration"), "fstab, at startup, priority 25");
        QVERIFY(!memory.contains(blockLink) && !sleep.contains(blockLink));
        QFile file(dir.filePath("area"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        const auto alias = dir.filePath("alias");
        QVERIFY(file.link(alias));
        QTemporaryDir devDir("/dev/shm/pseXXXXXX");
        QVERIFY(devDir.isValid());
        const auto devAlias = devDir.filePath("swap");
        QVERIFY(file.link(devAlias));
        const auto hardLink = dir.filePath("hard-link +Ü");
        std::error_code error;
        std::filesystem::create_hard_link(file.filesystemFileName(), QFile(hardLink).filesystemFileName(), error);
        QVERIFY(!error);
        const auto originalTable = e.fstab.text;
        e.fstab.text += "\n" + file.fileName() + " none swap defaults\n" + alias + " none swap pri=11";
        refresh();
        QVERIFY(field(memory, file.fileName(), "Configuration").contains("priority 11"));
        QVERIFY(!memory.contains(alias));
        e.fstab.text = originalTable;
        e.swaps.text += file.fileName() + " file 1024 0 -5\n";
        e.fstab.text += "\n" + alias + " none swap pri=11 0 0";
        e.fstab.text += "\n" + devAlias + " none swap pri=13 0 0";
        const auto unit = "tmp-" + dir.path().section('/', -1) + "-hard\\x2dlink\\x20\\x2b\\xc3\\x9c.swap";
        e.units << Unit{"/etc/systemd/system/" + unit, {"[Swap]\nWhat=" + hardLink, {}}};
        e.wantedUnits << unit;
        refresh();
        const auto config = field(memory, file.fileName(), "Configuration");
        QVERIFY(config.contains("priority 11") && config.contains(unit));
        QVERIFY(config.contains("priority 13"));
        QVERIFY(!memory.contains(devAlias) && !sleep.contains(devAlias));
        QVERIFY(!memory.contains(alias) && !sleep.contains(alias));
        QVERIFY(!memory.contains(hardLink) && !sleep.contains(hardLink));
        QTemporaryDir privateDir(dir.filePath("privateXXXXXX"));
        QVERIFY(privateDir.isValid());
        const auto hidden = privateDir.filePath("hidden");
        QVERIFY(file.link(hidden));
        e.fstab.text += "\n" + hidden + " none swap defaults";
        QVERIFY(QFile::setPermissions(privateDir.path(), QFileDevice::ReadOwner));
        const bool denied = !QFile::exists(hidden);
        refresh();
        if (denied) {
            QCOMPARE(field(memory, hidden, "Activity"), "Unknown");
            QVERIFY(sleep.contains(hidden + " — Permission denied"));
            const auto original = e.blocks.text;
            e.blocks.text.replace("/data/@swap", privateDir.path()).replace("/dev/vdb1", "/dev/loop3");
            refresh();
            for (const auto &page : {memory, sleep}) {
                QVERIFY(page.contains("Other swap — Permission denied"));
                QVERIFY(!page.join('|').contains(hidden));
            }
            e.blocks.text = original;
        }
        QVERIFY(QFile::setPermissions(privateDir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        refresh();
        QVERIFY(!memory.contains(hidden) && !sleep.contains(hidden));
        QVERIFY(QFile::remove(hidden));
        refresh();
        QCOMPARE(field(memory, hidden, "Activity"), "Inactive");
        QVERIFY(!sleep.contains(hidden + " — Permission denied"));
        e.swaps.text = "Filename Type Size Used Priority\n/swapfile file 1024 0 -2\n";
        e.fstab.text = "PARTLABEL=swap-part none swap noauto\nUUID=missing none swap\n/swapfile none swap";
        refresh();
        QCOMPARE(field(memory, "/swapfile", "Configuration"), "fstab, at startup");
        QCOMPARE(field(memory, "UUID=missing", "Configuration"), "fstab, at startup");
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/vda2", "Activity"), "Inactive");
            QCOMPARE(field(page, "/dev/vda2", "Device capacity"), "2.00 MiB");
            QCOMPARE(field(page, "UUID=missing", "Capacity"), "Unknown");
        }
        e.swaps.text += "/swap\\134040file file 1024 0 -3\n";
        e.fstab.text = R"(/swap\\040file none swap pri=41
/swap\040file none swap pri=42
/swap\0431 none swap pri=43)";
        refresh();
        QCOMPARE(field(memory, "/swap\\040file", "Activity"), "Active");
        QCOMPARE(field(memory, "/swap\\040file", "Configuration"), "fstab, at startup, priority 41");
        QCOMPARE(field(memory, "/swap file", "Configuration"), "fstab, at startup, priority 42");
        QCOMPARE(field(memory, "/swap\\0431", "Configuration"), "fstab, at startup, priority 43");
        e.fstab.text.prepend(QStringLiteral("/bad\0path none swap pri=51\n/bad\\040\0path none swap pri=52\n"));
        refresh();
        QVERIFY(memory.contains("/etc/fstab — Unknown format") && sleep.contains("/etc/fstab — Unknown format"));
        QVERIFY(!memory.join(' ').contains("priority 51") && !memory.join(' ').contains("priority 52"));
        QCOMPARE(field(memory, "/swap\\0431", "Configuration"), "fstab, at startup, priority 43");
    }

    void ext4()
    {
        fileSwap();
        refresh();
        for (const auto &page : {memory, sleep}) {
            QVERIFY(page.contains("/swap file"));
            QVERIFY(page.contains("UUID=root-id"));
            QVERIFY(page.contains("Offset mismatch"));
            QVERIFY(page.contains("64"));
        }
        QVERIFY(sleep.contains("resume=UUID=root-id resume_offset=64"));
        QVERIFY(sleep.contains("Configured offset 32, current offset 64 (kernel pages)."));
        QVERIFY(sleep.join(' ').contains("Plaintext swap"));
        auto &e = source.data;
        const auto name = QStringLiteral("/swap\u00a0file");
        source.mappings[name] = source.mappings.value("/swap file");
        e.swaps.text.replace("/swap\\040file", name);
        e.fstab.text = name + " none swap pri=8";
        refresh();
        QCOMPARE(field(memory, name, "Configuration"), "fstab, at startup, priority 8");
        QCOMPARE(field(sleep, name, "Resume role"), "Offset mismatch");
        QVERIFY(sleep.contains("resume=UUID=root-id resume_offset=64"));
        e.swaps.text.replace(name, "/swap\\040file");
        e.fstab.text.clear();
        e.commandLine.text = "resume=UUID=root-id resume-offset=64";
        refresh();
        QCOMPARE(field(memory, "/swap file", "Resume role"), "Target matches");
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.commandLine.text = "resume=UUID=root-id resume_offset=32";
        e.grub.text = "GRUB_CMDLINE_LINUX=resume=UUID=root-id\nGRUB_CMDLINE_LINUX_DEFAULT=\"quiet \\\nresume_offset=32\"";
        refresh();
        QVERIFY(resumeUnknown() && !sleep.join(' ').contains("/etc/default/grub differs"));
        QVERIFY(!sleep.contains("Correction preview"));
        e.grub.text = "GRUB_CMDLINE_LINUX=resume=UUID=root-id";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        e.grub.text.clear();
        e.offset.text = "128";
        refresh();
        QVERIFY(sleep.join(' ').contains("running kernel and configured resume settings differ"));
        QVERIFY(!sleep.contains("Correction preview") && !memory.contains("Target matches"));
        e.offset.text = "32";
        refresh();
        QVERIFY(sleep.contains("resume=UUID=root-id resume_offset=64"));
        e.offset.text = "0";
        e.blocks.text.replace("\"uuid\":\"root-id\"", "\"uuid\":\"root-id\",\"label\":\"Swap Disk\"");
        e.commandLine.text = "resume=\"LABEL=Swap Disk\" resume_offset=32";
        e.initResume.text = "RESUME='LABEL=Swap Disk' # literal label";
        refresh();
        const auto preview = sleep.value(sleep.indexOf("Correction preview") + 1);
        QCOMPARE(preview, "resume=\"LABEL=Swap Disk\" resume_offset=64");
        e.commandLine.text = "resume=LABEL=\"Swap Disk\" resume_offset=32";
        refresh();
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.commandLine.text = preview;
        refresh();
        QCOMPARE(field(memory, "/swap file", "Resume role"), "Target matches");
        e.commandLine.text.clear();
        e.blocks.text.replace("Swap Disk", QStringLiteral("Swap\u00a0Disk"));
        e.initResume.text = QStringLiteral("RESUME='LABEL=Swap\u00a0Disk'");
        refresh();
        e.commandLine.text = sleep.value(sleep.indexOf("Correction preview") + 1);
        QCOMPARE(e.commandLine.text, QStringLiteral("resume=\"LABEL=Swap\u00a0Disk\" resume_offset=64"));
        refresh();
        QCOMPARE(field(memory, "/swap file", "Resume role"), "Target matches");
        e.blocks.text.replace(QStringLiteral("Swap\u00a0Disk"), "Swap Disk");
        e.blocks.text.replace("Swap Disk", "Swap \\\"Disk\\\"");
        e.initResume.text = "RESUME='LABEL=Swap \"Disk\"'";
        e.commandLine.text.clear();
        refresh();
        e.commandLine.text = sleep.value(sleep.indexOf("Correction preview") + 1);
        QCOMPARE(e.commandLine.text, "resume=/dev/vda1 resume_offset=64");
        refresh();
        QCOMPARE(field(memory, "/swap file", "Resume role"), "Target matches");
        e.initResume.text.clear();
        e.commandLine.text = "other='prefix resume=UUID=root-id resume_offset=12345 suffix'";
        refresh();
        QVERIFY(sleep.contains("resume=/dev/vda1 resume_offset=64"));
        QVERIFY(sleep.contains("Hidden") && sleep.join(' ').contains("Configured offset Hidden"));
        QVERIFY(!sleep.join(' ').contains("12345") && !sleep.join(' ').contains("resume=UUID=root-id"));
        e.commandLine.text = "resume=UUID=root-id resume_offset=32";
        source.data.resume = {{}, "Permission denied"};
        refresh();
        QVERIFY(resumeUnknown() && !sleep.contains("Correction preview"));
        source.data.resume = {"0:0", {}};
        source.mappings["/swap file"].position.text = "524288";
        source.data.offset.text = "invalid";
        refresh();
        QVERIFY(resumeUnknown() && !memory.contains("Target matches"));
        source.data.offset.text = "0";
        refresh();
        QVERIFY(sleep.contains("Target matches") && memory.contains("Target matches"));
        QVERIFY(sleep.join(' ').contains("Actual resume is untested."));
        QVERIFY(!sleep.contains("Correction preview") && !memory.contains("Offset mismatch"));
        source.data.kernelCmdline.text = "resume=UUID=root-id";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs"));
        QVERIFY(!sleep.contains("Target matches"));
        source.data.kernelCmdline.text += " resume_offset=32";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        source.mappings["/swap file"].position = {{}, "Permission denied"};
        refresh();
        QVERIFY(sleep.contains("Permission denied") && memory.contains("Permission denied"));
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        QVERIFY(!memory.contains("Target matches"));
        source.mappings["/swap file"].position = {"524289", {}};
        refresh();
        QVERIFY(sleep.contains("Cannot verify a page-aligned offset"));
        QVERIFY(!sleep.contains("Correction preview"));
    }

    void ambiguous()
    {
        fileSwap();
        source.data.swaps.text += "/swap2 file 4096 0 -4\n";
        source.mappings["/swap2"] = {"/dev/vda1", "ext4", {"131072", {}}, 4096};
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("Swap area") + 1), "/swap2");
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/swap2", "Resume role"), "Target matches");
            QCOMPARE(field(page, "/swap file", "Resume role"), "Configured device");
        }
        source.data.commandLine.text.replace("offset=32", "offset=40");
        refresh();
        QVERIFY(sleep.join(' ').contains("Several swap areas"));
        QVERIFY(!memory.contains("Target matches"));
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        source.mappings["/swap2"] = {{}, {}, {{}, "Permission denied"}};
        refresh();
        QVERIFY(resumeUnknown() && !sleep.contains("Correction preview"));
        QVERIFY(!memory.contains("Target matches") && !sleep.contains("Target matches"));
        source.mappings["/swap file"] = {{}, {}, {{}, "Permission denied"}};
        refresh();
        QVERIFY(resumeUnknown() && !sleep.join(' ').contains("No active swap matches"));
        source.data.swaps.text = "Filename Type Size Used Priority\n/a\\012b file 2048 0 1\n/a\\134012b file 2048 0 2\n";
        source.mappings["/a\nb"] = {"/dev/vda1", "ext4", {"163840", {}}, 4096};
        source.mappings["/a\\012b"] = {"/dev/vda1", "ext4", {"131072", {}}, 4096};
        refresh();
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/a\nb", "Resume role"), "Target matches");
            QCOMPARE(field(page, "/a\\012b", "Physical offset (pages)"), "32");
        }
    }

    void volatileSwap()
    {
        auto &e = source.data;
        e.swaps.text += "/dev/zram0 partition 2048 1024 100\n";
        e.commandLine.text = "resume=/dev/zram0";
        refresh();
        QVERIFY(memory.contains("Active") && memory.contains("Compressed RAM (zram)"));
        QVERIFY(memory.contains("1.00 MiB"));
        QVERIFY(sleep.join(' ').contains("Use persistent swap on disk"));
        QVERIFY(!sleep.contains("Target matches"));
        e.swaps.text += "/dev/dm-1 partition 2048 0 1\n";
        e.commandLine.text = "resume=/dev/mapper/vg-swap";
        e.crypttab.text = "safe UUID=luks-id /dev/urandom plain,swap";
        refresh();
        QVERIFY(sleep.join(' ').contains("new random key"));
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/zram0", "Resume role"), "Blocked");
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        }
        QVERIFY(!sleep.contains("Target matches"));
        e.crypttab.text = "safe UUID=luks-id /dev/hwrng plain";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        QTemporaryDir keys("/tmp/pseXXXXXX");
        QVERIFY(keys.isValid());
        const auto key = keys.filePath("SENTINEL");
        QVERIFY(QFile::link("/dev/urandom", key));
        e.crypttab.text = "safe UUID=luks-id " + key + " plain";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        e.crypttab.text = R"(safe UUID=luks-id /dev/\165random plain)";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        e.crypttab.text = R"(safe UUID=luks-id /dev/\134165random plain)";
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        QVERIFY(!sleep.join(' ').contains("new random key"));
        e.crypttab.text = R"(safe PARTLABEL=Disk\101 /dev/\165random plain)";
        e.blocks.text.replace("encrypted-part", R"(Disk\\101)");
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Encryption").contains("persistent key configured"));
        QVERIFY(sleep.contains("Target matches"));
        e.blocks.text.replace(R"(Disk\\101)", "DiskA");
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        e.blocks.text.replace("DiskA", QStringLiteral("Disk\ufffd"));
        e.crypttab.text = R"(safe PARTLABEL=Disk\377 /dev/urandom plain)";
        refresh();
        QVERIFY(!sleep.join(' ').contains("new random key"));
        e.crypttab.text = R"(safe PARTLABEL=Disk\357\277\275 /dev/urandom plain)";
        refresh();
        QVERIFY(sleep.join(' ').contains("new random key"));
        e.blocks.text.replace(QStringLiteral("Disk\ufffd"), "Crypt Disk");
        e.crypttab.text = "safe PARTLABEL=Crypt\\040Disk /dev/urandom plain,swap";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        e.blocks.text.replace("Crypt Disk", "encrypted-part");
        e.crypttab.text = "safe PARTLABEL=encrypted-part /dev/urandom plain,swap";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("new random key") && !sleep.contains("Target matches"));
        e.blocks.text.replace("\"uuid\":\"btrfs-id\"", "\"uuid\":\"btrfs-id\",\"partlabel\":\"encrypted-part\"");
        refresh();
        for (const auto &page : {memory, sleep, volumes}) {
            QVERIFY(field(page, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
            QVERIFY(page.contains("Multiple devices match the crypttab source for /dev/mapper/safe."));
        }
        QCOMPARE(field(sleep, "/dev/mapper/vg-swap", "Resume role"), "Unknown");
        e.crypttab.text = "safe UUID=unrelated /dev/urandom plain,swap";
        refresh();
        QVERIFY(field(memory, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        e.crypttab.text = "safe UUID=unrelated none luks";
        refresh();
        QVERIFY(field(sleep, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        for (const auto argument : {"none", "/dev/urandom"}) {
            e.crypttab.text = QStringLiteral("safe UUID=luks-id %1 luks,keyscript=/SENTINEL").arg(argument);
            refresh();
            for (const auto &page : {memory, sleep, volumes})
                QVERIFY(field(page, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
            e.crypttab.text += ",swap";
            refresh();
            QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
            QVERIFY(field(sleep, "/dev/mapper/vg-swap", "Encryption").contains("reformat"));
        }
        e.crypttab.text = "safe UUID=luks-id none luks,swap";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(field(sleep, "/dev/mapper/vg-swap", "Encryption").contains("reformat"));
        QVERIFY(!sleep.contains("Target matches") && !sleep.join(' ').contains("new random key"));
        e.crypttab.text += "\nsafe UUID=luks-id none luks";
        refresh();
        for (const auto &page : {memory, sleep, volumes}) {
            QVERIFY(page.join(' ').contains("Multiple entries in /etc/crypttab"));
            QVERIFY(field(page, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        }
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches"));
        e.crypttab.text = "safe UUID=luks-id none luks";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        QVERIFY(!sleep.join(' ').contains("Use persistent swap on disk"));
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/zram0", "Resume role"), "Blocked");
            QCOMPARE(field(page, "/dev/mapper/vg-swap", "Resume role"), "Target matches");
        }
        const auto blocks = e.blocks.text;
        e.blocks.text.replace(R"("type":"lvm")", R"("type":"crypt")")
            .replace(R"("fstype":"LVM2_member")", R"("fstype":"crypto_LUKS","uuid":"inner-id")");
        e.crypttab.text = "vg-swap UUID=inner-id none luks";
        refresh();
        for (const auto &page : {memory, sleep, volumes})
            QVERIFY(field(page, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        e.crypttab.text += "\nsafe UUID=luks-id none luks";
        refresh();
        for (const auto &page : {memory, sleep, volumes})
            QVERIFY(field(page, "/dev/mapper/vg-swap", "Encryption").contains("persistent key configured"));
        e.blocks.text = blocks;
        e.swaps.text = "Filename Type Size Used Priority\n/swap file 2048 0 -2\n";
        source.mappings["/swap"] = {"/dev/mapper/vg-swap", "ext4", {"4096", {}}, 4096};
        e.commandLine.text = "resume=UUID=lv-id resume_offset=1";
        for (const auto option : {"tmp", "tmp=ext4", "swap=no"}) {
            e.crypttab.text = QStringLiteral("safe UUID=luks-id none luks,%1").arg(option);
            refresh();
            for (const auto &page : {memory, sleep}) {
                QCOMPARE(field(page, "/swap", "Resume role"), "Blocked");
                QVERIFY(field(page, "/swap", "Encryption").contains("reformat"));
            }
            QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        }
        e.crypttab.text = "safe UUID=luks-id none luks";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        source.mappings["/swap"] = {"/dev/zram0", "ext4", {"4096", {}}, 4096};
        e.commandLine.text = "resume=/dev/zram0 resume_offset=1";
        refresh();
        QCOMPARE(field(memory, "/swap", "Type"), "Swap file");
        QCOMPARE(field(sleep, "/swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("Use persistent swap on disk"));
        e.blocks.text.replace("/dev/vda3", "/dev/zram1");
        e.swaps.text = "Filename Type Size Used Priority\n/dev/dm-1 partition 2048 0 1\n";
        e.commandLine.text = "resume=UUID=lv-id";
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Type"), "Logical volume");
        QCOMPARE(field(sleep, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("Use persistent swap on disk"));
        e.blocks.text.replace("/dev/zram1", "/dev/ram1").replace("\"8:3\"", "\"1:1\"");
        refresh();
        QCOMPARE(field(memory, "/dev/mapper/vg-swap", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("A RAM disk loses its contents"));
        QVERIFY(!sleep.join(' ').contains("zram") && !sleep.contains("Target matches"));
        e.blocks.text.replace("/dev/zram0", "/dev/ram0").replace("\"252:0\"", "\"1:0\"");
        e.swaps.text = "Filename Type Size Used Priority\n/dev/ram0 partition 2048 0 1\n";
        e.commandLine.text = "resume=/dev/ram0";
        refresh();
        QCOMPARE(field(memory, "/dev/ram0", "Activity"), "Active");
        QCOMPARE(field(sleep, "/dev/ram0", "Resume role"), "Blocked");
        QVERIFY(sleep.join(' ').contains("Use persistent swap on disk"));
        QVERIFY(!sleep.contains("Target matches") && !sleep.join(' ').contains("zram"));
        e.swaps.text = "Filename Type Size Used Priority\n";
        e.fstab.text = "/dev/ram0 none swap noauto";
        refresh();
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/ram0", "Activity"), "Inactive");
            QCOMPARE(field(page, "/dev/ram0", "Resume role"), "Blocked");
        }
    }

    void targets()
    {
        QVERIFY(swapFields("  #/other none swap noauto 0 0").isEmpty());
        QVERIFY(swapFields("/dev/vda /swapdata ext4 defaults 0 0 # swap").isEmpty());
        QVERIFY(swapFields("/other none # swap").isEmpty());
        QCOMPARE(swapFields("  /other\tnone\tswap\tnoauto 0 0 # saved").value(0), "/other");
        QVERIFY(Sleep::kernelArguments("quiet -- resume=example").isEmpty());
        QVERIFY(Sleep::startupArguments("quiet -- resume=example").contains("resume=example"));
        QVERIFY(Sleep::startupArguments("quiet -- noresume").contains("noresume"));
        QVERIFY(Sleep::startupArguments("quiet -- \"noresume").contains("noresume"));
        QVERIFY(Sleep::startupArguments("quiet -- re'sume'=example").contains("resume=example"));
        QVERIFY(Sleep::startupArguments("quiet -- noresume=x").isEmpty());
        QVERIFY(Sleep::startupArguments("quiet -- other=\"x resume=example\"").contains("resume=example"));
        QVERIFY(Sleep::startupArguments("quiet -- other=\"resume=example\"").isEmpty());
        QCOMPARE(Sleep::kernelArguments("quiet \"noresume"), QStringList{"noresume"});
        QCOMPARE(Sleep::kernelArguments("quiet \"nohibernate SENTINEL"), QStringList{"nohibernate"});
        QCOMPARE(Sleep::kernelArguments("hibernate=\"noresume SENTINEL"), QStringList{"hibernate=noresume"});
        QVERIFY(Sleep::kernelArguments("hibernate=\"nocompress").isEmpty());
        QVERIFY(Sleep::kernelArguments("quiet -- \"noresume").isEmpty());
        QVERIFY(Sleep::kernelArguments("quiet other=\"resume=example noresume\"").isEmpty());
        QCOMPARE(Sleep::kernelArguments("quiet resume=example -- noresume"), QStringList{"resume=example"});
        QString issue;
        QVERIFY(Sleep::startupOverrides("GRUB_CMDLINE_LINUX='quiet --'\nGRUB_CMDLINE_LINUX_DEFAULT=resume=example",
                                        {}, issue).contains("resume=example"));
        const QString grouped = "GRUB_CMDLINE_LINUX='quiet \"other=x resume=UUID=first\"'";
        QVERIFY(Sleep::startupOverrides(grouped, {}, issue).contains("resume=UUID=first"));
        QVERIFY(Sleep::startupOverrides(grouped + "\nGRUB_CMDLINE_LINUX=quiet", {}, issue).isEmpty());
        const auto spaced = QStringLiteral("GRUB_CMDLINE_LINUX='quiet\u00a0resume=/dev/vda2'");
        QVERIFY(Sleep::startupOverrides(spaced, {}, issue).contains("resume=/dev/vda2"));
        QVERIFY(Sleep::startupOverrides(spaced + "\nGRUB_CMDLINE_LINUX='quiet \"other=word nohibernate\" # resume=ignored'", {}, issue).isEmpty());
        for (const QString suffix : {"RECOVERY", "XEN_REPLACE", "XEN_REPLACE_DEFAULT"}) {
            const auto key = "GRUB_CMDLINE_LINUX_" + suffix + '=';
            const auto other = "GRUB_CMDLINE_LINUX_DEFAULT=quiet\n" + key + "'single resume=UUID=other'";
            QVERIFY(Sleep::grubArguments(other, issue).isEmpty() && issue.isEmpty());
            QVERIFY(Sleep::startupOverrides(other, {}, issue).contains("resume=UUID=other"));
            QVERIFY(Sleep::startupOverrides(other + '\n' + key + "quiet", {}, issue).isEmpty() && issue.isEmpty());
            const QString split = "GRUB_CMDLINE_LINUX_DEFAULT='quiet --'\n" + key;
            QVERIFY(Sleep::startupOverrides(split + "nohibernate", {}, issue).contains("nohibernate"));
            QVERIFY(Sleep::startupOverrides(split + "'-- nohibernate'", {}, issue).isEmpty() && issue.isEmpty());
        }
        const QString normal = "GRUB_CMDLINE_LINUX='quiet --'\nGRUB_CMDLINE_LINUX_DEFAULT=nohibernate\n";
        QVERIFY(Sleep::startupOverrides(normal, {}, issue).isEmpty() && issue.isEmpty());
        QVERIFY(Sleep::startupOverrides(normal + "GRUB_CMDLINE_LINUX_XEN_REPLACE=quiet", {}, issue).contains("nohibernate"));
        QVERIFY(Sleep::startupOverrides(normal + "GRUB_CMDLINE_LINUX_RECOVERY=hibernate=no", {}, issue).contains("hibernate=no"));
        QVERIFY(Sleep::grubArguments(normal + "GRUB_CMDLINE_LINUX_RECOVERY=hibernate=no", issue).isEmpty());
        QCOMPARE(Sleep::grubArguments("GRUB_CMDLINE_LINUX=noresume", issue), QStringList{"noresume"});
        QCOMPARE(Sleep::grubArguments("export GRUB_CMDLINE_LINUX_DEFAULT=resume=UUID=other", issue), QStringList{"resume=UUID=other"});
        QCOMPARE(Sleep::grubArguments("GRUB_CMDLINE_LINUX=no\"res\"ume", issue), QStringList{"noresume"});
        QVERIFY(Sleep::grubArguments("GRUB_CMDLINE_LINUX=quiet\nGRUB_CMDLINE_LINUX_DEFAULT=$extra", issue).isEmpty());
        QVERIFY(!issue.isEmpty());
        QVERIFY(Sleep::grubArguments("GRUB_CMDLINE_LINUX=noresume\nGRUB_CMDLINE_LINUX=quiet", issue).isEmpty());
        QVERIFY(issue.isEmpty());
        const auto append = Sleep::bootConfig({}, {}, 0);
        const QString base = "GRUB_CMDLINE_LINUX=noresume\n";
        const QString quiet = "GRUB_CMDLINE_LINUX=quiet\n";
        QCOMPARE(Sleep::grubArguments(base + quiet + append, issue, append), QStringList{"noresume"});
        QVERIFY(Sleep::grubArguments(base + append + '\n' + quiet, issue, append).isEmpty());
        QCOMPARE(Sleep::grubArguments(quiet + append + "\nGRUB_CMDLINE_LINUX_DEFAULT=quiet", issue, append), QStringList{"noresume"});
        QVERIFY(Sleep::grubArguments("GRUB_CMDLINE_LINUX='quiet --'\n" + append, issue, append).isEmpty());

        auto &e = source.data;
        e.swaps.text += "/dev/vda2 partition 2048 0 3\n/data/@swap/file file 4096 0 4\n";
        source.mappings["/data/@swap/file"] = {"/dev/vdb1", "btrfs", {"198122980", {}}, 4096};
        e.commandLine.text = "other='prefix resume=SENTINEL suffix'";
        refresh();
        QVERIFY(resumeUnknown() && !sleep.contains("Target matches"));
        e.commandLine.text = "other=prefix' resume=SENTINEL suffix'";
        e.kernelCmdline.text = "other=prefix'part resume_offset=SENTINEL suffix='joined resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Hidden") && sleep.contains("resume=/dev/vda2"));
        e.kernelCmdline.text.replace("/dev/vda2", "UUID=swap-id");
        refresh();
        QVERIFY(sleep.contains("Hidden") && sleep.contains("resume=UUID=swap-id"));
        e.commandLine.text = "other=don't secret='prefix resume=SENTINEL";
        e.kernelCmdline.text = "other=don't secret='prefix resume_offset=SENTINEL";
        refresh();
        QCOMPARE(sleep.count("Hidden"), 2);
        for (const auto prefix : {"secret=prefix'", "secret=prefix'part"}) {
            e.commandLine.text = QStringLiteral("%1 resume=SENTINEL").arg(prefix);
            e.kernelCmdline.text = QStringLiteral("%1 resume_offset=SENTINEL").arg(prefix);
            refresh();
            QCOMPARE(sleep.count("Hidden"), 2);
        }
        for (const auto line : {"other=don't resume=/dev/vda2 tag=can't",
                                "other=don't resume=/dev/vda2 tag=users'",
                                "other=users' secret='prefix resume=SENTINEL suffix' resume=/dev/vda2",
                                "other=users' secret='prefix resume=SENTINEL' resume=/dev/vda2",
                                "other=users' secret='prefix resume=SENTINEL'x resume=/dev/vda2",
                                "other=users' resume=/dev/vda2 secret='prefix resume=SENTINEL'x",
                                "secret=prefix' resume=SENTINEL suffix=value' tag='ok' resume=/dev/vda2",
                                "other=users' foo=bar secret=prefix' resume=SENTINEL suffix' resume=/dev/vda2",
                                "secret=prefix' foo=bar \"resume=SENTINEL\" suffix=value' resume=/dev/vda2",
                                "secret=prefix' foo=bar suffix='joined resume=/dev/vda2",
                                "other=users' foo=bar secret='prefix resume=SENTINEL suffix=value'x resume=/dev/vda2",
                                "other=users' foo=bar resume=/dev/vda2 secret='prefix resume=SENTINEL suffix=value'x",
                                "secret=prefix' resume=SENTINEL suffix=value' tag=users' resume=/dev/vda2",
                                "secret=prefix' resume=SENTINEL suffix=value' 'quiet' resume=/dev/vda2",
                                "other=users' foo=bar resume=/dev/vda2 secret='prefix suffix=value'",
                                "other=users' foo=bar secret='prefix resume=SENTINEL ' resume=/dev/vda2",
                                "secret=prefix' resume=SENTINEL suffix='joined tag='ok' resume=/dev/vda2",
                                "other=users' \"resume=/dev/vda2\" secret=prefix' resume=SENTINEL suffix'",
                                "other=users' \"resume=/dev/vda2\" secret=prefix' literal suffix'",
                                "other=don't secret='prefix resume=SENTINEL suffix' tag=can't resume=/dev/vda2",
                                "other=don't secret=prefix' resume=SENTINEL suffix' resume=/dev/vda2",
                                "other=don't secret=prefix'part resume=SENTINEL suffix='joined resume=/dev/vda2",
                                "other=don't secret=prefix'part resume=SENTINEL suffix='joined resume=/dev/vda2 tag=can't"}) {
            e.commandLine.text = e.kernelCmdline.text = line;
            refresh();
            QCOMPARE(sleep.count("resume=/dev/vda2"), 2);
            QCOMPARE(sleep.contains("Target matches"), !e.commandLine.text.contains("SENTINEL"));
        }
        e.kernelCmdline.text.clear();
        e.commandLine.text = "resume=PARTUUID=part-id";
        e.initResume.text = "RESUME=UUID=swap-id\nOTHER=SENTINEL";
        e.commandLine.text += " resume_offset=\"32 secret=SENTINEL";
        refresh();
        QVERIFY(sleep.join(' ').contains("conflicting or invalid resume settings"));
        QVERIFY(!memory.contains("Target matches") && !sleep.contains("Correction preview"));
        e.commandLine.text = "resume=PARTUUID=part-id";
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        QCOMPARE(sleep.value(sleep.indexOf("Swap area") + 1), "/dev/vda2");
        e.initResume.text = "export RESUME=none";
        refresh();
        QVERIFY(sleep.join(' ').contains("different resume targets"));
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "export\t RESUME='UUID=swap-id'";
        e.grub.text = "export GRUB_CMDLINE_LINUX=\"resume=/dev/other\"";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        e.grub.text = "export GRUB_CMDLINE_LINUX=\"quiet\" GRUB_CMDLINE_LINUX_DEFAULT=\"resume=/dev/other\"";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.grub.text += "\nGRUB_CMDLINE_LINUX=quiet";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        e.grub.text += "\nGRUB_CMDLINE_LINUX_DEFAULT=resume=/dev/other\nexport GRUB_CMDLINE_LINUX GRUB_CMDLINE_LINUX_DEFAULT";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        QVERIFY(!sleep.join(' ').contains("Incomplete GRUB command line"));
        e.grub.text.replace("/dev/other", "/dev/vda2");
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.grub.text.clear();
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("initramfs-tools") + 1), "UUID=swap-id");
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "export OTHER=SENTINEL RESUME=none";
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("initramfs-tools") + 1), "Unknown");
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text += "\nRESUME=none\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=none\nif false; then\n RESUME=UUID=swap-id\nfi";
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("initramfs-tools") + 1), "Unknown");
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "RESUME=none\nOTHER=x; if false; then\nRESUME=UUID=swap-id\nfi";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "OTHER='x; if false; then'; NEXT=y\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id\nunset OTHER_RESUME";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text += "\nunset RESUME";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.initResume.text = "RESUME=UUID=swap-id\nunset OTHER; export RESUME";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text += "\nunset -f helper; unset RESUME";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "RESUME=UUID=swap-id\nunset \\\n  RESUME";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        for (const auto removal : {"if true; then unset RESUME; fi", "unset 2>/dev/null RESUME"}) {
            e.initResume.text = QStringLiteral("RESUME=UUID=swap-id\n") + removal;
            refresh();
            QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        }
        e.initResume.text = "OTHER=\"first\nRESUME=SENTINEL\nlast\"";
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("initramfs-tools") + 1), "Unknown");
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "RESUME=none\nOTHER=prefix\\\nRESUME=UUID=swap-id";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id\nRESU\\\nME=none";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "OTHER=prefix\\\\\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "OTHER=prefix\\\nSUFFIX=value\nRESUME=UUID=swap-id";
        e.grub.text = "OTHER=\"first\nsecond\nthird\"\nGRUB_CMDLINE_LINUX=resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "OTHER=\"first\nlast\"; if false; then\nRESUME=UUID=swap-id\nfi";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "OTHER=\"first\nlast\"; # done\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.grub.text = "GRUB_DISTRIBUTOR=`( . /etc/os-release; echo ${NAME} )`\nGRUB_CMDLINE_LINUX=resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        const QString distributor = "GRUB_DISTRIBUTOR=$( . /etc/os-release; echo ${NAME:-Ubuntu} )";
        e.grub.text = distributor + "\nGRUB_CMDLINE_LINUX=resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        QCOMPARE(Sleep::grubArguments(distributor + "\n" + append, issue, append), QStringList{"noresume"});
        QVERIFY(issue.isEmpty());
        for (const auto line : {distributor + "; return 0\nGRUB_CMDLINE_LINUX=quiet", distributor + " return 0\nGRUB_CMDLINE_LINUX=quiet",
                                distributor + "\nGRUB_CMDLINE_LINUX=$(echo quiet; echo noresume)"}) {
            QVERIFY(Sleep::grubArguments(line, issue).isEmpty());
            QVERIFY(!issue.isEmpty());
        }
        for (const auto command : {"OTHER=x \\\nreturn;", "OTHER=x return 0", "export BEFORE=y; OTHER=x return 0",
                                   "OTHER=x >/dev/null return 0"}) {
            e.initResume.text = QStringLiteral("RESUME=none\n%1\nRESUME=UUID=swap-id").arg(command);
            refresh();
            QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        }
        e.initResume.text = "OTHER=x NEXT=y\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=none\nOTHER=x \\\nNEXT=y;\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id\nOTHER=prefix\\\n#suffix RESUME=none";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "RESUME=UUID=swap-id\nOTHER=prefix \\\n#suffix RESUME=none";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "OTHER=\"first\n" + QStringLiteral("more\n").repeated(4096) + "last\"\nRESUME=UUID=swap-id";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id";
        e.grub.text = "OTHER='first\nGRUB_CMDLINE_LINUX=resume=SENTINEL\nlast'";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "# if false; then\nRESUME=UUID=swap-id\n";
        e.initResume.text += "true\nOTHER_RESUME=none";
        e.grub.text = "GRUB_CMDLINE_LINUX=resume=/dev/vda2\ntrue\nOTHER_GRUB_CMDLINE_LINUX=resume=/dev/other";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text += "\ntrue >/dev/null; RESUME=none";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id";
        e.grub.text += "\nif false; then GRUB_CMDLINE_LINUX=resume=/dev/other; fi";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QVERIFY(!sleep.contains("Target matches"));
        e.grub.text = "if true; then\n GRUB_CMDLINE_LINUX=resume=/dev/vda2\nfi";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QVERIFY(!memory.contains("Target matches"));
        e.grub.text.clear();
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.initResume.text = "RESUME=UUID=swap-id;";
        e.grub.text = "GRUB_CMDLINE_LINUX=\"resume=/dev/vda2\"; # SENTINEL";
        refresh();
        QVERIFY(sleep.contains("Target matches") && sleep.contains("resume=/dev/vda2"));
        e.grub.text.clear();
        for (const auto invalid : {"RESUME=UUID=swap-id;OTHER=SENTINEL", "RESUME=UUID=swap-id>SENTINEL"}) {
            e.initResume.text = invalid;
            refresh();
            QVERIFY(sleep.join(' ').contains("conflicting or invalid resume settings"));
            QVERIFY(!memory.contains("Target matches") && !sleep.contains("Correction preview"));
        }
        e.initResume.text = "RESUME=\"$(lookup --token SENTINEL)\"";
        refresh();
        QCOMPARE(sleep.value(sleep.indexOf("initramfs-tools") + 1), "Unknown");
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.initResume.text = "RESUME=UUID=swap-id";
        for (const auto line : {"quiet secret=SENTINEL", "", "# resume=SENTINEL", "resume_offset=0"}) {
            e.kernelCmdline.text = line;
            refresh();
            QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs"));
            QVERIFY(!memory.contains("Target matches") && !sleep.contains("Correction preview"));
        }
        e.kernelCmdline.text.clear();
        const auto blocks = e.blocks.text;
        for (const auto fields : {R"("type":"part")", R"("fstype":"swap")", R"("type":"part","fstype":null)"}) {
            e.blocks.text = blocks;
            e.blocks.text.replace(R"("type":"part","fstype":"swap")", fields);
            refresh();
            const bool valid = QString(fields).endsWith("null");
            QVERIFY(!volumes.contains("/dev/vda2"));
            QCOMPARE(volumes.contains("Incomplete block device information from lsblk."), !valid);
            for (const auto &page : {memory, sleep}) {
                QCOMPARE(page.contains("Incomplete block device information from lsblk."), !valid);
                QCOMPARE(field(page, "/dev/vda2", "Encryption"), "Unknown");
            }
            for (const auto &page : {memory, sleep})
                QCOMPARE(field(page, "/dev/vda2", "Resume role"), valid ? "Target matches" : "Unknown");
            QVERIFY(!sleep.contains("Correction preview"));
        }
        e.blocks.text = blocks;
        e.commandLine.text = "resume=PARTLABEL=swap-part";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Target matches");
        e.blocks.text.replace("encrypted-part", "swap-part");
        refresh();
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.blocks.text.replace("swap-part", "Swap Partition");
        e.commandLine.text = "resume=/dev/disk/by-partlabel/Swap\\x20Partition";
        refresh();
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.blocks.text.replace("\"uuid\":\"luks-id\",\"partlabel\":\"Swap Partition\"", "\"uuid\":\"luks-id\"");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Target matches");
        e.commandLine.text = R"(resume="/dev/disk/by-partlabel/Swap Partition")";
        refresh();
        QVERIFY(!sleep.contains("Target matches"));
        e.commandLine.text = R"(resume="PARTLABEL=Swap Partition")";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Target matches");
        e.blocks.text.replace("Swap Partition", QStringLiteral("Swap\ufffd"));
        e.commandLine.text = R"(resume=/dev/disk/by-partlabel/Swap\xff)";
        refresh();
        QVERIFY(!sleep.contains("Target matches"));
        e.commandLine.text = R"(resume=/dev/disk/by-partlabel/Swap\xef\xbf\xbd)";
        refresh();
        QVERIFY(!sleep.contains("Target matches"));
        e.commandLine.text = QStringLiteral("resume=/dev/disk/by-partlabel/Swap\ufffd");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Target matches");
        e.blocks.text.replace(QStringLiteral("Swap\ufffd"), "Swap Partition");
        e.commandLine.text = "resume=PARTUUID=part-id";
        e.commandLine.text.prepend("other=\"prefix resume=SENTINEL noresume suffix\" ");
        e.grub.text = "GRUB_CMDLINE_LINUX=\"other=\\\"prefix resume=SENTINEL suffix\\\" resume=/dev/vda2\"";
        e.kernelCmdline.text = "other='prefix resume_offset=SENTINEL suffix' resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs") && !sleep.contains("Target matches"));
        e.kernelCmdline.text = "other='prefix noresume suffix' resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs") && !sleep.contains("Target matches"));
        e.kernelCmdline.text = "other=\"prefix resume_offset=SENTINEL noresume suffix\" resume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("Disabled"));
        e.grub.text = "GRUB_CMDLINE_LINUX='other=foo\\\" resume=UUID=lv-id'";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs") && !sleep.contains("Target matches"));
        e.grub.text = "GRUB_CMDLINE_LINUX=\"other=prefix' resume=SENTINEL suffix' resume=/dev/vda2\"";
        refresh();
        QVERIFY(sleep.contains("/etc/default/grub") && sleep.contains("Target matches"));
        e.grub.text = "GRUB_CMDLINE_LINUX_DEFAULT=\"quiet secret=SENTINEL resume=UUID=swap-id\"";
        e.kernelCmdline.text = "root=UUID=root-id secret=SENTINEL resume=UUID=lv-id";
        refresh();
        QVERIFY(sleep.contains("/etc/default/grub") && sleep.contains("/etc/kernel/cmdline"));
        QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs"));
        QVERIFY(!sleep.contains("Target matches"));
        e.kernelCmdline.text = "resume=/dev/disk/by-label/Swap\\x20Disk";
        refresh();
        QVERIFY(sleep.contains("resume=/dev/disk/by-label/Swap\\x20Disk"));
        e.kernelCmdline.text.prepend("other=don't ");
        refresh();
        QVERIFY(sleep.contains("Hidden") && sleep.join(' ').contains("/etc/kernel/cmdline differs"));
        e.blocks.text.replace("\"uuid\":\"swap-id\"", "\"uuid\":\"swap-id\",\"label\":\"Swap Disk\"");
        refresh();
        QVERIFY(sleep.contains("resume=/dev/disk/by-label/Swap\\x20Disk"));
        QVERIFY(sleep.contains("Target matches"));
        e.blocks.text.replace(",\"label\":\"Swap Disk\"", "");
        e.kernelCmdline.text = "  # resume=SENTINEL\nresume=/dev/vda2";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.grub.text = "GRUB_CMDLINE_LINUX=\"quiet resume=UUID=swap-id other=a#b\" # resume=SENTINEL";
        refresh();
        QVERIFY(sleep.contains("/etc/default/grub") && sleep.contains("Target matches"));
        e.grub.text.replace("UUID=swap-id", "UUID=lv-id");
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.grub.text = "GRUB_CMDLINE_LINUX=quiet\\ resume=UUID=lv-id";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        QVERIFY(!sleep.contains("Target matches"));
        e.grub.text = "GRUB_CMDLINE_LINUX_DEFAULT=\"resume=UUID=lv-id\"\nGRUB_CMDLINE_LINUX=\"quiet --\"";
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("/etc/default/grub"));
        e.grub.text.replace("quiet --", "quiet");
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs") && !sleep.contains("Target matches"));
        e.grub.text = "EXTRA=noresume\nGRUB_CMDLINE_LINUX_DEFAULT=\"quiet $EXTRA\"";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(sleep.join(' ').contains("Check the generated boot entry") && !sleep.contains("Target matches"));
        e.grub.text = "GRUB_CMDLINE_LINUX=noresume\nGRUB_CMDLINE_LINUX=\"$GRUB_CMDLINE_LINUX quiet\"";
        refresh();
        QVERIFY(sleep.join(' ').contains("Check the generated boot entry"));
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.grub.text.remove("$GRUB_CMDLINE_LINUX ");
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        for (const auto &setting : {"GRUB_CMDLINE_LINUX=\"quiet --\"\nGRUB_CMDLINE_LINUX_DEFAULT=\"$GRUB_CMDLINE_LINUX_DEFAULT splash\"",
                                    "GRUB_CMDLINE_LINUX='other=$GRUB_CMDLINE_LINUX resume=/dev/vda2'",
                                    "GRUB_CMDLINE_LINUX=\"other=\\$GRUB_CMDLINE_LINUX resume=/dev/vda2\""}) {
            e.grub.text = setting;
            refresh();
            QVERIFY(sleep.contains("Target matches") && !sleep.join(' ').contains("Check the generated boot entry"));
        }
        e.grub.text = "GRUB_CMDLINE_LINUX_DEFAULT=\"quiet \\\nnoresume\"";
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(!sleep.contains("Target matches") && !sleep.contains("Correction preview"));
        e.grub.text.prepend("GRUB_CMDLINE_LINUX=noresume\n");
        refresh();
        QVERIFY(sleep.join(' ').contains("Incomplete GRUB command line"));
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs") && !sleep.contains("Target matches"));
        e.grub.text.replace("LINUX=noresume", "LINUX=\"quiet --\"");
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("/etc/default/grub"));
        e.grub.text.clear();
        e.kernelCmdline.text.clear();
        e.commandLine.text = "resume=UUID=btrfs-id resume_offset=42";
        refresh();
        QVERIFY(sleep.join(' ').contains("different resume targets"));
        QVERIFY(!sleep.contains("Correction preview"));
        e.initResume.text.clear();
        refresh();
        QVERIFY(sleep.contains("resume=UUID=btrfs-id resume_offset=198122980"));
        source.mappings["/data/@swap/file"].position = {{}, "btrfs unavailable"};
        refresh();
        QVERIFY(sleep.contains("btrfs unavailable") && !sleep.contains("Correction preview"));
        source.mappings["/data/@swap/file"] = {{}, "btrfs", {{}, "ambiguous Btrfs member"}, 4096};
        refresh();
        QVERIFY(sleep.contains("ambiguous Btrfs member") && resumeUnknown());
        QVERIFY(!sleep.contains("Correction preview") && !memory.contains("UUID=btrfs-id"));
        source.mappings["/data/@swap/file"].device = "/dev/vdb1";
        e.commandLine.text = "resume=UUID=absent";
        refresh();
        QVERIFY(sleep.join(' ').contains("Cannot identify UUID=absent"));
        e.commandLine.text = "resume=UUID=root-id";
        refresh();
        QVERIFY(sleep.join(' ').contains("No active swap matches UUID=root-id"));
        e.swaps.text += "/dev/unknown partition 1024 0 1\n";
        refresh();
        QVERIFY(resumeUnknown() && !sleep.join(' ').contains("No active swap matches"));
        e.swaps.text.remove("/dev/unknown partition 1024 0 1\n");
        for (const auto flag : {"noresume", "nohibernate", "hibernate=no", "hibernate=noresume", "noresume=1", "nohibernate=SENTINEL",
                                "hibernate=noresume,nocompress", "hibernate=noSENTINEL"}) {
            e.commandLine.text = QStringLiteral("other=don't %1 resume=UUID=swap-id").arg(flag);
            refresh();
            QVERIFY(sleep.contains("Disabled") && !sleep.contains("Target matches"));
        }
        e.commandLine.text = QStringLiteral("quiet \ufeffnoresume resume=UUID=swap-id");
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("Disabled"));
        e.commandLine.text = "hibernate=nocompress,noresume resume=UUID=swap-id";
        e.kernelCmdline.text = "hibernate=noresume resume=UUID=swap-id";
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/kernel/cmdline differs") && !sleep.contains("Target matches"));
        e.kernelCmdline.text.clear();
        refresh();
        QVERIFY(sleep.contains("Target matches") && !sleep.contains("Disabled"));
        e.blocks.text.replace("\"uuid\":\"swap-id\"", QStringLiteral("\"uuid\":\"swap-id\",\"label\":\"Swap\u2003Disk\""));
        e.blocks.text.replace("\"uuid\":\"lv-id\"", "\"uuid\":\"lv-id\",\"label\":\"Swap\"");
        e.commandLine.text = QStringLiteral("resume=LABEL=Swap\u2003Disk");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Target matches");
        QCOMPARE(sleep.value(sleep.indexOf("Swap area") + 1), "/dev/vda2");
        e.commandLine.text.clear();
        for (auto *sourceFile : {&e.commandLine, &e.initResume}) {
            sourceFile->error = "Permission denied";
            refresh();
            QVERIFY(resumeUnknown() && !sleep.join(' ').contains("No static target"));
            sourceFile->error.clear();
        }
        refresh();
        QVERIFY(sleep.join(' ').contains("No static target"));
        e.commandLine.text = "resume_offset=64";
        refresh();
        QVERIFY(sleep.join(' ').contains("A resume offset needs a device"));
        QVERIFY(!sleep.join(' ').contains("No static target"));
        e.commandLine.text.clear();
        for (const auto &arg : {"resume=", "resume_offset=0"}) {
            e.kernelCmdline.text = arg;
            refresh();
            QVERIFY(sleep.join(' ').contains("conflicting or invalid resume settings"));
            e.kernelCmdline.text.clear();
            e.grub.text = QStringLiteral("GRUB_CMDLINE_LINUX=%1").arg(arg);
            refresh();
            QVERIFY(sleep.join(' ').contains("conflicting or invalid resume settings"));
            e.grub.text.clear();
        }
        e.resume.text = "8:2";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        e.offset = {{}, "Permission denied"};
        e.grub.text = "GRUB_CMDLINE_LINUX=\"resume=/dev/vda2 resume_offset=17\"";
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        QVERIFY(sleep.contains("Permission denied") && !sleep.join(' ').contains("conflicting or invalid"));
        e.grub.text += "\nGRUB_CMDLINE_LINUX_DEFAULT=resume_offset=42";
        refresh();
        QVERIFY(sleep.join(' ').contains("conflicting or invalid resume settings"));
        QVERIFY(!sleep.join(' ').contains("/etc/default/grub differs"));
        e.grub.text.replace("42", "017");
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Resume role"), "Unknown");
        e.offset = {"0", {}};
        refresh();
        QVERIFY(sleep.join(' ').contains("/etc/default/grub differs"));
        e.grub.text.clear();
        e.initResume.text = "RESUME=none";
        e.logind.text = "no";
        e.states.text = "freeze mem";
        refresh();
        QVERIFY(!sleep.contains("Target matches"));
        QVERIFY(sleep.join(' ').contains("running kernel and configured resume settings differ"));
        QVERIFY(sleep.contains("Unsupported") && sleep.join(' ').contains("logind does not offer hibernation"));
    }

    void bootVolumes()
    {
        Snapshot s;
        auto add = [&](QString path, QString type, QStringList parents, QStringList mounts) {
            auto &d = s.devices[path];
            d.path = path;
            d.type = type;
            d.parents = parents;
            d.mounts = mounts;
        };
        add("/dev/a", "part", {}, {});
        add("/dev/b", "part", {}, {});
        add("/dev/mapper/a", "crypt", {"/dev/a"}, {});
        add("/dev/mapper/b", "crypt", {"/dev/b"}, {});
        add("/dev/lv", "lvm", {"/dev/mapper/a", "/dev/mapper/b"}, {"/"});
        add("/dev/c", "part", {}, {"/boot/efi"});
        auto boot = [&](QString path) { return s.suppliesBoot(s.devices[path]); };
        QVERIFY(boot("/dev/a") == true && boot("/dev/b") == true && boot("/dev/c") == false);
        s.devices["/dev/lv"].uuid = "boot-id";
        s.evidence.fstab.text = R"(UUID="boot-id" / ext4 defaults)";
        QVERIFY(boot("/dev/a") == true && boot("/dev/c") == false);
        s.evidence.fstab.text = "/dev/c /boot ext4 defaults";
        QVERIFY(!boot("/dev/a").has_value());
        s.devices["/dev/c"].mounts << "/boot";
        QVERIFY(boot("/dev/a") == false && boot("/dev/b") == false);
        s.devices["/dev/c"].type = "loop";
        QVERIFY(!boot("/dev/a").has_value());
        s.devices["/dev/c"].mounts.clear();
        s.devices["/dev/mapper/a"].mounts << "/boot";
        QVERIFY(!boot("/dev/a").has_value());
        s.evidence.fstab.text = "/dev/mapper/a /boot ext4 defaults";
        QVERIFY(boot("/dev/a") == true && boot("/dev/b") == false);
        s.devices["/dev/mapper/b"].mounts << "/boot/grub";
        QVERIFY(boot("/dev/a") == true && boot("/dev/b") == true);
        s.evidence.grub.error = "unreadable";
        QVERIFY(boot("/dev/a") == true && s.fixedSlot(s.devices["/dev/a"]));
        s.evidence.grub.error.clear();
        s.devices["/dev/mapper/a"].parents.clear();
        QVERIFY(!boot("/dev/b").has_value());
        s.devices["/dev/mapper/a"].parents = {"/dev/a"};
        s.devices["/dev/mapper/b"].parents.clear();
        QVERIFY(!boot("/dev/b").has_value());
    }

    void visibility()
    {
        auto &e = source.data;
        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/loop4","maj:min":"7:4","type":"loop","fstype":"crypto_LUKS","uuid":"image","children":[
                {"name":"/dev/mapper/image","maj:min":"253:4","type":"crypt","fstype":"LVM2_member","children":[
                    {"name":"/dev/mapper/image-lv","maj:min":"253:5","type":"lvm","fstype":"swap","uuid":"hidden"}]}]},
            {"name":"/dev/loop7","maj:min":"7:7","type":"loop","fstype":"squashfs","children":[
                {"name":"/dev/loop7p1","maj:min":"259:5","type":"part","fstype":"swap","uuid":"part"}]},
            {"name":"/dev/vdb1","maj:min":"8:17","type":"part","fstype":"ext4"}
        ]})";
        auto check = [&] {
            refresh();
            const auto text = (memory + sleep + volumes + hardware).join('|');
            QVERIFY(!text.contains("/dev/loop") && !text.contains("/dev/mapper/image") && !text.contains("/dev/vdb1"));
            QVERIFY(volumes.contains("No encrypted volumes detected"));
            const auto setup = vm->property("setup").toMap();
            QVERIFY(setup["choices"].toList().isEmpty());
            const auto methods = QJsonDocument::fromVariant(setup["methods"]).toJson();
            QVERIFY(!methods.contains("/dev/loop") && !methods.contains("/dev/mapper/image"));
            QVERIFY(!methods.contains("1 available"));
        };
        check();
        QVERIFY(!memory.contains("Other swap"));
        e.fstab.text = "/dev/mapper/image-lv none swap noauto,pri=13 0 0";
        check();
        QVERIFY(memory.contains("Other swap") && memory.contains("Inactive") && memory.contains("fstab, manual (noauto), priority 13"));
        e.units << Unit{"/etc/systemd/system/dev-loop7p1.swap", {"[Swap]\nWhat=/dev/loop7p1\nPriority=23", {}}};
        e.wantedUnits << "dev-loop7p1.swap";
        e.swaps.text += "/dev/mapper/image-lv partition 2048 0 42\n";
        check();
        QVERIFY(memory.contains("Active") && memory.contains("42") && memory.contains("fstab, manual (noauto), priority 13"));
        QVERIFY(memory.contains("systemd swap unit (requested by another unit), priority 23"));
        e.units.clear();
        e.wantedUnits.clear();
        QCOMPARE(vm->property("setup").toMap()["active"].toInt(), 1);
        e.commandLine.text = "resume=UUID=hidden";
        refresh();
        QVERIFY(sleep.contains("Target matches"));
        QCOMPARE(sleep.value(sleep.indexOf("Swap area") + 1), "/dev/mapper/image-lv");
        QVERIFY(field(sleep, "/dev/mapper/image-lv", "Type").isEmpty());
        e.commandLine.text.clear();
        check();
        QVERIFY(!sleep.contains("Target matches"));
        e.blocks.text.replace(R"("type":"loop","fstype":"squashfs")", R"("type":"disk","fstype":null)");
        e.blocks.text.replace("/dev/loop7", "/dev/nvme0n1").replace("7:7", "8:32");
        e.swaps.text += "/dev/unknown partition 2048 0 41\n";
        refresh();
        const auto setup = vm->property("setup").toMap();
        const auto choices = setup["choices"].toList();
        QCOMPARE(choices.size(), 1);
        QCOMPARE(choices.first().toMap()["path"], "/dev/nvme0n1p1");
        const auto methods = QJsonDocument::fromVariant(setup["methods"]).toJson();
        QVERIFY(methods.contains("1 available") && methods.contains("Managed elsewhere or status unknown"));

        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/loop4","maj:min":"7:4","type":"loop","fstype":"ext4","mountpoints":["/mnt/image"]},
            {"name":"/dev/vdb1","maj:min":"8:17","type":"part","fstype":"ext4","mountpoints":["/","/mnt/image/data"]}
        ]})";
        e.swaps.text = "Filename Type Size Used Priority\n";
        e.fstab.text = "/mnt/image/file none swap pri=17 0 0\n/mnt/images/file none swap defaults 0 0\n"
                       "/mnt/image/data/file none swap defaults 0 0\n/mnt/image/../disk/file none swap defaults 0 0\n"
                       "/mnt/disk/../image/file none swap pri=18 0 0";
        e.units << Unit{"/etc/systemd/system/mnt-image-unit.swap", {"[Swap]\nWhat=/mnt/image/unit\nPriority=19", {}}};
        e.wantedUnits << "mnt-image-unit.swap";
        e.rootFs = "ext4";
        e.newPath = "/pse.swap";
        e.freeBytes = 20LL << 30;
        refresh();
        const auto listed = (memory + sleep).join('|') + QJsonDocument::fromVariant(vm->property("setup")).toJson();
        QVERIFY(!listed.contains("/mnt/image/file") && !listed.contains("/mnt/disk/../image/file"));
        QVERIFY(!listed.contains("/mnt/image/unit") && !listed.contains("mnt-image-unit.swap"));
        QVERIFY(memory.contains("/mnt/images/file") && memory.contains("/mnt/image/data/file") && memory.contains("/mnt/image/../disk/file"));
        QVERIFY(memory.contains("fstab, at startup, priority 17") && memory.contains("fstab, at startup, priority 18"));
        QVERIFY(memory.contains("systemd swap unit (requested by another unit), priority 19"));
        QCOMPARE(vm->property("setup").toMap()["choices"].toList().size(), 1);
        QVERIFY(listed.contains("New swap file on ext4"));
        e.blocks.text.replace(R"("/","/mnt/image/data")", R"("/mnt/image/data")").replace(R"(["/mnt/image"])", R"(["/mnt/image","/"])");
        refresh();
        const auto root = vm->property("setup").toMap();
        QVERIFY(root["choices"].toList().isEmpty());
        QVERIFY(QJsonDocument::fromVariant(root["methods"]).toJson().contains("The swap location is on a disk image."));
        e.blocks.text.replace(R"(["/mnt/image","/"])", R"(["/var"])");
        e.newPath = "/var/pse-swap/swapfile";
        refresh();
        QVERIFY(vm->property("setup").toMap()["choices"].toList().isEmpty());
        e.blocks.text.replace(R"("/mnt/image/data")", R"("/var","/mnt/image/data")").replace("8:17", "253:48");
        refresh();
        QVERIFY(vm->property("setup").toMap()["choices"].toList().isEmpty());
        e.newBacking = "/dev/loop4";
        refresh();
        QVERIFY(vm->property("setup").toMap()["choices"].toList().isEmpty());
        e.newBacking = "/dev/vdb1";
        refresh();
        QCOMPARE(vm->property("setup").toMap()["choices"].toList().size(), 1);
        e.newBacking.clear();

        QTemporaryDir base;
        QVERIFY(base.isValid());
        const auto image = base.filePath("image");
        const auto link = base.filePath("link");
        QVERIFY(QDir().mkdir(image) && QFile::link(image, link));
        QFile swap(image + "/swap");
        QVERIFY(swap.open(QIODevice::WriteOnly));
        swap.close();
        QVERIFY(QFile::link(base.path(), image + "/outside"));
        e.blocks.text = R"({"blockdevices":[{"name":"/dev/loop4","maj:min":"7:4","type":"loop","fstype":"ext4","mountpoints":["MOUNT"]}]})";
        e.blocks.text.replace("MOUNT", image);
        e.units.clear();
        e.wantedUnits.clear();
        e.fstab.text = link + "/swap none swap defaults\n" + image + "/outside/ordinary none swap defaults";
        refresh();
        QVERIFY(!memory.contains(link + "/swap") && !sleep.contains(link + "/swap"));
        QVERIFY(memory.contains(image + "/outside/ordinary") && sleep.contains(image + "/outside/ordinary"));
        e.fstab.text = "/dev/loop8p1 none swap defaults";
        e.swaps.text += "/dev/unidentified partition 2048 0 3\n";
        refresh();
        auto hiddenActivity = [&] { return memory.value(memory.indexOf("Other swap") + 2); };
        QCOMPARE(hiddenActivity(), "Unknown");
        e.swaps.text = "Filename Type Size Used Priority\n";
        refresh();
        QCOMPARE(hiddenActivity(), "Inactive");
    }

    void disclosure()
    {
        auto &e = source.data;
        e.swaps.text += "/file file 8192 0 3\n";
        source.mappings["/file"] = {"/dev/vda1", "xfs", {"409600", {}}, 4096};
        refresh(false);
        QVERIFY(memory.contains("Activity") && memory.contains("Used") && !memory.contains("Identifier"));
        QVERIFY(sleep.contains("Secure Boot") && !sleep.contains("Kernel arguments"));
        for (auto *module : {vm, hib}) {
            const auto groups = cards(module->mainUi(), "systemDetails");
            QVERIFY(!groups.isEmpty());
            for (auto *group : groups)
                group->setProperty("expanded", true);
            const auto visible = labels(module->mainUi());
            QVERIFY(visible.contains("Identifier") && visible.contains("xfs"));
            QCOMPARE(field(visible, "/file", "Physical offset (pages)"), "100");
            for (auto *group : groups)
                group->setProperty("expanded", false);
            QVERIFY(!labels(module->mainUi()).contains("Identifier"));
        }
        e.swaps.text = "Filename Type Size Used Priority\n";
        e.blocks.text.replace(R"("uuid":"lv-id")", R"("uuid":"lv-id","mountpoints":["/data","/data","/home"],"label":"Archive")");
        e.blocks.text.replace(R"("blockdevices": [)", R"("blockdevices": [
            {"name":"/dev/mapper/standalone","maj:min":"253:9","type":"crypt","fstype":"ext4","mountpoints":["/extra"]},)");
        refresh(false);
        const auto list = cards(disk->mainUi());
        QCOMPARE(list.size(), 2);
        QVERIFY(volumes.contains("/dev/vda3") && volumes.contains("Archive") && volumes.contains("/data, /home"));
        QVERIFY(volumes.contains("Manage encryption…") && volumes.contains("/extra"));
        QVERIFY(volumes.contains("TPM unlock…"));
        QVERIFY(!volumes.contains("Security key…"));
        QCOMPARE(hardware.count("/dev/vda3"), 1);
        QVERIFY(hardware.contains("/data, /home"));
        QVERIFY(!hardware.contains("/dev/mapper/standalone"));
        QVERIFY(!volumes.contains("Identifier") && !volumes.contains("Backed by"));
        for (auto *item : list) {
            item->setProperty("expanded", true);
            QVERIFY(labels(item).contains("Identifier"));
            QCOMPARE(labels(disk->mainUi()).count("Hide details"), 1);
            QCOMPARE(labels(disk->mainUi()).count("Manage encryption…"), 1);
            item->setProperty("expanded", false);
            QVERIFY(!labels(item).contains("Identifier"));
        }
        e.blocks.text.replace("root-id", "luks-id");
        refresh(false);
        QVERIFY(volumes.contains("Cannot identify a unique device. Check the UUID and refresh."));
        QVERIFY(!volumes.contains("Manage encryption…") && !volumes.contains("Identifier"));
        QVERIFY(!hardware.contains("Drive unlock") && !hardware.contains("/dev/vda3"));
        for (auto *item : cards(disk->mainUi()))
            item->setProperty("expanded", true);
        const auto expanded = labels(disk->mainUi());
        QVERIFY(expanded.contains("Identifier") && !expanded.contains("Manage encryption…"));
        QVERIFY(expanded.contains("Cannot identify a unique device. Check the UUID and refresh."));
        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/vda","type":"disk","maj:min":"8:0","fstype":"crypto_LUKS","uuid":"root-id",
             "children":[{"name":"/dev/mapper/root","type":"crypt","maj:min":"253:1","fstype":"ext4","mountpoints":["/"]}]},
            {"name":"/dev/vdb","type":"disk","maj:min":"8:1","fstype":"vfat","mountpoints":["/boot"]}]})";
        refresh(false);
        QVERIFY(volumes.contains("TPM unlock…"));
        QCOMPARE(hardware.count("System drive\n/dev/vda"), 1);
        QVERIFY(!volumes.contains("Security key…"));
        e.blocks.text.replace("/dev/vda", "/dev/loop0").replace("8:0", "7:0");
        refresh(false);
        QVERIFY(!hardware.contains("Drive unlock") && !volumes.contains("TPM unlock…"));
        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/vda","type":"disk","maj:min":"8:0","fstype":"ext4","mountpoints":["/"]},
            {"name":"/dev/vdb","type":"disk","maj:min":"8:1","fstype":"crypto_LUKS","uuid":"same"},
            {"name":"/dev/vdc","type":"disk","maj:min":"8:2","fstype":"crypto_LUKS","uuid":"same"},
            {"name":"/dev/vdd","type":"disk","maj:min":"8:3","fstype":"crypto_LUKS","uuid":"other"},
            {"name":"/dev/vde","type":"disk","maj:min":"8:4","fstype":"crypto_LUKS","uuid":"last"}]})";
        refresh(false);
        QCOMPARE(volumes.count("Security key…"), 2);
        QCOMPARE(volumes.count("Manage encryption…"), 2);
        QCOMPARE(volumes.count("TPM unlock…"), 2);
        QVERIFY(!hardware.contains("Security key…") && hardware.contains("/dev/vde"));
        QCOMPARE(cards(tpm->mainUi(), "driveUnlock").size(), 2);
        e.blocks.text = R"({"blockdevices":[
            {"name":"/dev/nvme0n1p5","type":"part","maj:min":"259:5","fstype":"crypto_LUKS","uuid":"system",
             "children":[{"name":"/dev/mapper/root","type":"crypt","maj:min":"253:1","fstype":"ext4","mountpoints":["/"]}]},
            {"name":"/dev/vdb","type":"disk","maj:min":"8:1","fstype":"crypto_LUKS","uuid":"two",
             "children":[{"name":"/dev/mapper/home","type":"crypt","maj:min":"253:2","fstype":"ext4",
                          "mountpoints":["/home","/home","/media/very-long-mount-point-for-backups"]}]},
            {"name":"/dev/vdc12345","type":"part","maj:min":"8:2","fstype":"crypto_LUKS","uuid":"three"}]})";
        refresh(false);
        QQuickWindow window;
        auto *root = tpm->mainUi();
        root->setParentItem(window.contentItem());
        const auto detach = qScopeGuard([&] { root->setParentItem(nullptr); });
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const auto buttons = cards(root, "driveUnlock");
        const auto names = cards(root, "driveName");
        const auto mounts = cards(root, "driveLocation");
        QCOMPARE(buttons.size(), 3);
        QCOMPARE(names.size(), 3);
        QCOMPARE(mounts.size(), 3);
        const QStringList actions{"TPM unlock for system drive /dev/nvme0n1p5…", "TPM unlock for /dev/vdb…", "TPM unlock for /dev/vdc12345…"};
        for (int i = 0; i < 3; ++i) {
            const auto *accessible = QAccessible::queryAccessibleInterface(buttons.at(i));
            QVERIFY(accessible);
            QCOMPARE(accessible->text(QAccessible::Name), actions.at(i));
        }
        QCOMPARE(mounts.at(0)->property("text").toString(), "/");
        QCOMPARE(mounts.at(1)->property("text").toString(), "/home, /media/very-long-mount-point-for-backups");
        QCOMPARE(mounts.at(2)->property("text").toString(), "Not mounted");
        for (int width : {680, 360}) {
            window.resize(width, 580);
            root->setSize(window.size());
            QTRY_VERIFY(mounts.last()->mapToScene({}).x() > 0 && mounts.last()->mapToScene({}).x() < width * 0.7);
            for (int i = 0; i < 3; ++i) {
                const auto *button = buttons.at(i);
                const auto *mount = mounts.at(i);
                QVERIFY(button->isVisible() && button->width() > 0);
                QCOMPARE(button->isEnabled(), i != 1);
                QCOMPARE(button->width(), buttons.first()->width());
                QCOMPARE(button->mapToScene({}).x(), buttons.first()->mapToScene({}).x());
                QCOMPARE(mount->mapToScene({}).x(), mounts.first()->mapToScene({}).x());
                QVERIFY(mount->mapToScene({}).x() + mount->width() <= width);
                QVERIFY(mount->property("contentWidth").toReal() <= mount->width() + 1);
                QVERIFY(mount->property("contentHeight").toReal() <= mount->height() + 1);
                const auto *label = names.at(i);
                QVERIFY(label->property("contentWidth").toReal() <= label->width() + 1);
                QVERIFY(label->property("contentHeight").toReal() <= label->height() + 1);
            }
        }
        QVERIFY(QMetaObject::invokeMethod(tpm, "refresh"));
        QVERIFY(!buttons.first()->isEnabled());
        QTRY_VERIFY(!Inventory::instance().busy());
        QVERIFY(cards(root, "driveUnlock").first()->isEnabled());

        const QString resume = "The current hibernation settings prevent TPM unlock of the system drive at startup.";
        const QString open = "TPM unlock requires a locked data drive. After locking the drive, refresh this page.";
        auto availability = [&](const QStringList &reasons) {
            refresh(false);
            const auto management = cards(disk->mainUi(), "manageEncryption");
            const auto diskButtons = cards(disk->mainUi(), "diskDriveUnlock");
            const auto tpmButtons = cards(root, "driveUnlock");
            QCOMPARE(management.size(), reasons.size());
            QCOMPARE(diskButtons.size(), reasons.size());
            QCOMPARE(tpmButtons.size(), reasons.size());
            for (int i = 0; i < reasons.size(); ++i) {
                for (auto *button : {diskButtons[i], tpmButtons[i]}) {
                    QVERIFY(button->isVisible());
                    QCOMPARE(button->isEnabled(), reasons[i].isEmpty());
                    const auto *access = QAccessible::queryAccessibleInterface(button);
                    QVERIFY(access);
                    QCOMPARE(access->text(QAccessible::Description), reasons[i]);
                }
                QVERIFY(management[i]->isVisible() && management[i]->isEnabled());
            }
            for (const auto &reason : {resume, open}) {
                QCOMPARE(volumes.count(reason), reasons.count(reason));
                QCOMPARE(hardware.count(reason), reasons.contains(reason) ? 1 : 0);
            }
        };
        e.resume.text = "8:2";
        availability({resume, open, {}});
        QCOMPARE(cards(root, "driveLocation").first()->property("text").toString(), "/");
        e.resume.text = "0:0";
        e.initResume.text = "RESUME=/dev/vdb";
        availability({resume, open, {}});
        e.initResume.text.clear();
        e.commandLine.text = "quiet resume=UUID=system";
        availability({resume, open, {}});
        e.commandLine.text.clear();
        e.initResume.error = "Permission denied";
        availability({{}, open, {}});
        e.initResume.error.clear();
        availability({{}, open, {}});
        e.blocks.text = e.blocks.text.section("},\n            {", 0, 0) + "}]}";
        e.resume.text = "8:2";
        availability({resume});
        e.resume.text = "0:0";
        availability({{}});

        const QString mapping = R"(,"children":[{"name":"/dev/mapper/data","type":"crypt","fstype":"ext4","maj:min":"253:1"}])";
        const QString data = R"({"name":"/dev/vda","type":"disk","maj:min":"8:0","fstype":"crypto_LUKS","uuid":"data"%1})";
        auto drives = [&](const QString &child) {
            return R"({"blockdevices":[)" + data.arg(child) + "]}";
        };
        e.blocks.text = drives(mapping);
        e.resume.text = "8:2";
        availability({open});
        e.blocks.text = drives({});
        availability({{}});
        QVERIFY(QMetaObject::invokeMethod(tpm, "refresh"));
        QVERIFY(!cards(root, "driveUnlock").first()->isEnabled());
        QVERIFY(!cards(disk->mainUi(), "diskDriveUnlock").first()->isEnabled());
        QTRY_VERIFY(!Inventory::instance().busy());
        e.blocks.text = drives(mapping);
        availability({open});
        e.blocks.text = R"({"blockdevices":[)" + data.arg(mapping) + R"(,
            {"name":"/dev/vdb","type":"disk","maj:min":"8:1","fstype":"crypto_LUKS","uuid":"second",
             "children":[{"name":"/dev/mapper/second","type":"crypt","fstype":"ext4","maj:min":"253:2"}]},
            {"name":"/dev/vdc","type":"disk","maj:min":"8:2","fstype":"crypto_LUKS","uuid":"system",
             "children":[{"name":"/dev/mapper/root","type":"crypt","fstype":"ext4","maj:min":"253:3","mountpoints":["/"]}]}]})";
        availability({open, open, resume});
        e.blocks.text = drives(mapping);
        availability({open});
        e.blocks.text = drives({});
        availability({{}});
    }

    void tpmEvidence()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        auto &e = source.data;
        auto write = [&](const QString &path, const QByteArray &bytes) {
            QFile file(root.path() + path);
            QVERIFY(QDir().mkpath(QFileInfo(file).path()));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(bytes), bytes.size());
        };
        auto read = [&] {
            Probe::readBootFlags(e, root.path());
            Probe::readTpms(e, root.path());
            refresh(false, tpm);
        };
        const QString chips = "/sys/class/tpm", chip = chips + "/tpm0/";
        const QString log = "/sys/kernel/security/tpm0/binary_bios_measurements";
        const QString flags = "/sys/firmware/efi/efivars/", suffix = "-8be4df61-93ca-11d2-aa0d-00e098032b8c";
        const auto secure = flags + "SecureBoot" + suffix, setup = flags + "SetupMode" + suffix;
        read();
        QVERIFY(hardware.contains("TPM status unknown") && !hardware.contains("No TPM detected"));
        QVERIFY(QDir().mkpath(root.path() + chips));
        read();
        QVERIFY(hardware.contains("No TPM detected") && hardware.contains("Unknown"));
        write(chip + "tpm_version_major", "2");
        write("/dev/tpmrm0", "");
        write(secure, "abcd\1");
        write(setup, QByteArray(5, 0));
        read();
        QVERIFY(hardware.contains("Enabled") && hardware.contains("Unavailable"));
        QVERIFY(hardware.contains("The TPM check failed. Try refreshing the page."));
        QVERIFY(hardware.contains("TPM 2.0 detected") && !hardware.contains("TPM 2.0 is responding"));
        QVERIFY(!hardware.contains("/dev/tpmrm0") && !hardware.contains("Show registers"));
        const auto card = [&] { return cards(tpm->mainUi(), "tpmDevice").first(); };
        card()->setProperty("expanded", true);
        QVERIFY(labels(card()).contains("None reported") && !labels(card()).contains("Show registers"));
        write(secure, QByteArray(5, 0));
        QVERIFY(QFile::remove(root.path() + setup));
        read();
        QVERIFY(hardware.contains("Disabled") && hardware.contains("Unavailable"));
        QVERIFY(QFile::remove(root.path() + secure));
        write(setup, "abcd\1");
        read();
        QVERIFY(hardware.contains("Disabled") && hardware.contains("Unavailable"));
        write(secure, QByteArray(5, 0));
        write(setup, QByteArray(5, 0));
        write(log, "");
        read();
        QVERIFY(hardware.contains("Disabled") && hardware.contains("Empty"));
        if (geteuid() != 0) {
            for (const auto &path : {secure, log, QString("/dev/tpmrm0")})
                QVERIFY(QFile::setPermissions(root.path() + path, {}));
            read();
            QCOMPARE(hardware.count("Permission denied"), 2);
            auto *action = tpm->mainUi()->findChild<QObject *>("checkAsAdministrator");
            QVERIFY(action && action->property("enabled").toBool());
            QVERIFY(hardware.contains("TPM and boot log"));
            QVERIFY(hardware.contains("Choose Check as Administrator to read protected information."));
            write(setup, "abcd\1");
            read();
            QVERIFY(hardware.contains("Disabled"));
            for (const auto &path : {secure, log, QString("/dev/tpmrm0")})
                QVERIFY(QFile::setPermissions(root.path() + path, QFile::ReadOwner | QFile::WriteOwner));
        }
        write(log, "SENTINEL");
        read();
        QVERIFY(hardware.contains("Disabled") && hardware.contains("Available"));
        if (geteuid() != 0) {
            write(chip + "pcr-sha256/2", QByteArray(64, 'C'));
            QVERIFY(QFile::setPermissions(root.path() + chip + "pcr-sha256/2", {}));
        }
        write(chip + "pcr-sha256/0", QByteArray(64, '0'));
        write(chip + "pcr-sha256/1", QByteArray(64, '0'));
        write(chip + "pcr-sha256/11", QByteArray(64, 'B'));
        write(chip + "pcr-sha256/7", "invalid");
        write(chip + "pcr-sha1/0", QByteArray(40, 'a'));
        write(chips + "/tpm1/tpm_version_major", "1");
        read();
        QCOMPARE(e.tpms.size(), 2);
        QVERIFY(hardware.contains("Disabled") && hardware.contains("Available"));
        e.tpms[0].responding = true;
        e.tpms[0].manufacturer = "ABC";
        e.tpms[0].firmware = "0x0123456789ABCDEF";
        refresh(false, tpm);
        QVERIFY(hardware.contains("TPM 2.0 is responding (/dev/tpmrm0)") && !hardware.contains("ABC"));
        const auto devices = cards(tpm->mainUi(), "tpmDevice");
        QCOMPARE(devices.size(), 2);
        auto *first = devices.first();
        auto *show = first->findChild<QQuickItem *>("showDetails");
        auto *pcr = first->findChild<QQuickItem *>("showRegisters");
        QVERIFY(show && pcr);
        QVERIFY(!tpm->property("editable").toBool() && !tpm->buttons());
        const QString summary = "TPM 2.0 is responding (/dev/tpmrm0)";
        const auto accessible = [](QQuickItem *button) {
            auto *interface = QAccessible::queryAccessibleInterface(button);
            return interface ? interface->text(QAccessible::Name) : QString();
        };
        QCOMPARE(accessible(show), "Show details " + summary);
        QVERIFY(labels(devices.last()).contains("The response check requires TPM 2.0."));
        QVERIFY(QMetaObject::invokeMethod(show, "click"));
        QVERIFY(labels(first).contains(summary) && labels(first).contains("Available"));
        QCOMPARE(accessible(pcr), "Show registers " + summary);
        QVERIFY(labels(first).contains("ABC") && labels(first).contains(e.tpms[0].firmware));
        QVERIFY(!labels(first).contains("SHA256 PCR 0") && pcr->isVisible());
        QVERIFY(QMetaObject::invokeMethod(pcr, "click"));
        const auto text = labels(first);
        QVERIFY(text.contains(summary) && text.contains("Available"));
        if (geteuid() != 0)
            QCOMPARE(text.value(text.indexOf("SHA256 PCR 2") + 1), "Permission denied");
        QCOMPARE(text.count(QString(64, '0')), 2);
        for (const auto &id : {"SHA256 PCR 0", "SHA256 PCR 1", "SHA256 PCR 7", "SHA256 PCR 11", "SHA1 PCR 0"})
            QCOMPARE(text.count(id), 1);
        QCOMPARE(text.value(text.indexOf("SHA256 PCR 7") + 1), "Unknown");
        QCOMPARE(text.value(text.indexOf("SHA256 PCR 11") + 1), QString(64, 'B'));
        QCOMPARE(text.value(text.indexOf("SHA1 PCR 0") + 1), QString(40, 'a'));
        QVERIFY(!text.join(' ').contains("SENTINEL"));
        for (auto *item : first->findChildren<QQuickItem *>())
            QVERIFY(!item->isVisible() || item->property("text") != "Manage encryption…");
        QVERIFY(QMetaObject::invokeMethod(pcr, "click"));
        QVERIFY(!labels(first).contains("SHA256 PCR 0") && labels(first).contains("ABC"));
        QVERIFY(QMetaObject::invokeMethod(pcr, "click"));
        QVERIFY(!labels(devices.last()).contains("Device"));
        devices.last()->setProperty("expanded", true);
        QVERIFY(!devices.last()->findChild<QQuickItem *>("showRegisters")->isVisible());
        QVERIFY(labels(devices.last()).contains("1") && labels(first).contains("2"));
        QVERIFY(labels(devices.last()).contains("/dev/tpm1") && !labels(devices.last()).contains("ABC"));
        QVERIFY(QMetaObject::invokeMethod(show, "click"));
        QVERIFY(!labels(first).contains("ABC") && !labels(first).contains("SHA256 PCR 11"));
        QVERIFY(QMetaObject::invokeMethod(show, "click"));
        QVERIFY(!labels(first).contains("SHA256 PCR 11"));
        read();
        QVERIFY(!hardware.contains("ABC") && !hardware.contains("Device"));
        if (geteuid() != 0) {
            QVERIFY(QFile::setPermissions(root.path() + chip, QFile::ExeOwner));
            read();
            card()->setProperty("expanded", true);
            const auto fields = labels(card());
            QCOMPARE(fields.value(fields.indexOf("PCR banks") + 1), "Permission denied");
            QVERIFY(QFile::setPermissions(root.path() + chip, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
            QVERIFY(QFile::setPermissions(root.path() + chips, {}));
            read();
            QVERIFY(hardware.contains("TPM status unknown") && hardware.join(' ').contains("Permission denied"));
            QVERIFY(!hardware.contains("No TPM detected"));
            QVERIFY(QFile::setPermissions(root.path() + chips, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
    }

    void devices()
    {
        source.data.tpms << Tpm{"/dev/tpmrm0", {"2", {}}, "Device permissions allow access"};
        refresh();
        QVERIFY(!volumes.contains("UUID=root-id"));
        QVERIFY(volumes.contains("Manage encryption…"));
        Snapshot diskState;
        scan(diskState, source);
        const auto *volume = diskState.resolve("UUID=luks-id");
        QVERIFY(volume);
        diskState.evidence.crypttab.text = "# previous key-slot=1\nother UUID=root-id none luks,key-slot=1";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.crypttab.text += "\nsafe UUID=luks-id none luks,key-slot=1";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.crypttab.text = "missing UUID=other-id none luks,keyslot=0";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text = "cryptopts=target=root,source=UUID=other-id,keyslot=0";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text.replace("other-id", "luks-id");
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text = "cryptopts=source=/dev/disk/by-uuid/other-id,keyslot=0";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text.replace("other-id", "../by-label/root");
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text = "quiet # cryptopts=source=UUID=luks-id,keyslot=1";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.commandLine.text.clear();
        diskState.evidence.grub.text = "# GRUB_CMDLINE_LINUX=keyslot=1\nGRUB_CMDLINE_LINUX_DEFAULT=\"quiet cryptopts=source=UUID=other-id,keyslot=1\"";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.grub.text.replace("other-id", "luks-id");
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "export GRUB_CMDLINE_LINUX=\"cryptopts=source=UUID=luks-id,keyslot=1\"";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX=\"cryptopts=source=UUID=${ROOT_UUID},keyslot=1\"";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_TIMEOUT=5 # previously used key-slot=1";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX='quiet # cryptopts=source=UUID=luks-id,keyslot=1' # old";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX=\"quiet \\\nsplash # cryptopts=source=UUID=luks-id,keyslot=1\"";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = R"(GRUB_CMDLINE_LINUX=quiet\ #\ cryptopts=source=UUID=luks-id,keyslot=1)";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX=\"cryptopts=source=UUID=luks-id,\"\\\n\"keyslot=1\"";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX=\"cryptopts=source=UUID=other-id,keyslot=1\nquiet\"";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = "GRUB_CMDLINE_LINUX=quiet \\\n# previously used keyslot=1";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = R"(GRUB_CMDLINE_LINUX="cryptopts=source=UUID=other-id,luks";GRUB_CMDLINE_LINUX_DEFAULT="rd.luks.options=key-slot=1")";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.grub.text = R"(GRUB_CMDLINE_LINUX="ds=nocloud;s=/seed/ cryptopts=source=UUID=other-id,keyslot=1")";
        QVERIFY(!diskState.fixedSlot(*volume));
        diskState.evidence.grub.text.clear();
        diskState.evidence.kernelCmdline.text = "quiet rd.luks.options=key-slot=1";
        QVERIFY(diskState.fixedSlot(*volume));
        diskState.evidence.kernelCmdline.text.clear();
        diskState.evidence.crypttab.text = "safe UUID=luks-id none luks,keyslot=0";
        QVERIFY(diskState.fixedSlot(*volume));
        const auto original = source.data.blocks.text;
        source.data.blocks.text.replace("root-id", "luks-id");
        refresh();
        QVERIFY(!volumes.contains("Manage encryption…"));
        QVERIFY(volumes.contains("Cannot identify a unique device. Check the UUID and refresh."));
        source.data.blocks.text = original;
        refresh();
        QVERIFY(volumes.contains("Manage encryption…"));
        QVERIFY(!volumes.contains("Cannot identify a unique device. Check the UUID and refresh."));
        QVERIFY(!volumes.contains("/") && volumes.contains("UUID=luks-id") && volumes.contains("UUID=lv-id"));
        QVERIFY(!volumes.contains("/dev/vda1"));
        QCOMPARE(field(volumes, "/dev/vda3", "Encryption"), "LUKS container");
        QCOMPARE(field(volumes, "/dev/vda3", "Unlock"), "/dev/mapper/safe");
        QCOMPARE(field(volumes, "/dev/mapper/vg-swap", "Backed by"), "/dev/mapper/safe");
        source.data.blocks.text.replace("\"ext4\"", "\"BitLocker\"").replace("\"btrfs\"", "\"cs_fvault2\"");
        refresh();
        for (const auto &path : {"/dev/vda1", "/dev/vdb1"}) {
            QCOMPARE(field(volumes, path, "Encryption"), "Encrypted container");
            QVERIFY(field(volumes, path, "Unlock").isEmpty());
        }
        source.data.blocks.text.replace("\"type\":\"lvm\"", "\"type\":\"crypt\"");
        refresh();
        QCOMPARE(field(volumes, "/dev/mapper/safe", "Encryption"), "LUKS mapping, persistent key configured. Early unlock status is unknown.");
        QVERIFY(field(volumes, "/dev/mapper/vg-swap", "Encryption").contains("key lifetime unknown"));
        cards(tpm->mainUi(), "tpmDevice").first()->setProperty("expanded", true);
        hardware = labels(tpm->mainUi());
        QVERIFY(hardware.contains("/dev/tpmrm0") && hardware.contains("2"));
        source.data.tpms.first().access = "Permission denied";
        refresh();
        QVERIFY(hardware.contains("Permission denied") && !hardware.contains("No TPM detected"));
    }

    void inaccessible()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto missing = Probe().mapFile(dir.filePath("missing"));
        QVERIFY(missing.device.isEmpty() && missing.filesystem.isEmpty());
        QCOMPARE(missing.position.error, "Unavailable");
        fileSwap();
        auto &e = source.data;
        e.blocks = {{}, "Cannot start /usr/bin/lsblk"};
        e.fstab = {{}, "Permission denied"};
        e.logind = {{}, "Cannot contact systemd-logind"};
        e.tpmError = "Permission denied";
        refresh();
        for (const auto &page : {memory, sleep, volumes})
            QVERIFY(page.contains("Cannot start /usr/bin/lsblk"));
        QVERIFY(memory.join(' ').contains("Permission denied"));
        QVERIFY(sleep.contains("Cannot contact systemd-logind"));
        QVERIFY(hardware.contains("Permission denied"));
        for (auto *module : {vm, hib, disk, tpm}) {
            auto *action = module->mainUi()->findChild<QObject *>("checkAsAdministrator");
            QVERIFY(action && action->property("enabled").toBool());
            QCOMPARE(action->property("text").toString(), "Check as Administrator…");
            QVERIFY(!module->property("privileged").toBool());
            module->setProperty("needsSave", true);
            QVERIFY(!action->property("enabled").toBool());
            module->setProperty("needsSave", false);
            QVERIFY(action->property("enabled").toBool());
        }
        QVERIFY(!sleep.contains("Correction preview"));
        e.fstab = {"UUID=swap-id none swap defaults", {}};
        e.swaps.text += "/dev/vda2 partition 2048 0 3\n";
        refresh();
        for (const auto &page : {memory, sleep}) {
            QCOMPARE(field(page, "/dev/vda2", "Activity"), "Active");
            QCOMPARE(field(page, "UUID=swap-id", "Activity"), "Unknown");
        }
        e.swaps = {{}, "Permission denied"};
        e.blocks = {"invalid", {}};
        e.memory = {"SwapTotal: invalid kB", {}};
        refresh();
        QVERIFY(!memory.contains("No active swap") && !memory.contains("0 bytes"));
        QVERIFY(volumes.join(' ').contains("Cannot interpret"));
        QVERIFY(!volumes.contains("No encrypted volumes detected"));
        e.commandLine.text = "resume=/dev/vda2";
        e.fstab = {"/dev/vda2 none swap pri=SENTINEL", {}};
        e.swaps = {"Filename Type Size Used Priority\n/dev/vda2 partition -1 42 3", {}};
        refresh();
        QVERIFY(memory.contains("Incomplete swap record in /proc/swaps."));
        QVERIFY(!memory.contains("Inactive") && !memory.contains("No active swap"));
        QVERIFY(sleep.join(' ').contains("Cannot compare the target"));
        QVERIFY(!sleep.join(' ').contains("No active swap matches"));
        e.swaps = {"Filename Type Size Used Priority\n/dev/vda2 partition 1024 0 3\n", "Skipped entries with invalid UTF-8."};
        refresh();
        QCOMPARE(field(memory, "/dev/vda2", "Activity"), "Active");
        QVERIFY(sleep.join(' ').contains("invalid UTF-8") && !sleep.contains("Target matches"));
    }
};

QTEST_MAIN(InventoryTest)
#include "inventory_test.moc"
