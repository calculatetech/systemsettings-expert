// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "luks.h"
#include <QTemporaryDir>
#include <QProcess>
#include <QStandardPaths>
#include <QTest>
#include <libcryptsetup.h>
#include <unistd.h>

class LuksTest : public QObject
{
    Q_OBJECT
    const QString cryptsetup = QStandardPaths::findExecutable("cryptsetup", {"/usr/sbin", "/sbin", "/usr/bin", "/bin"});

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY2(!cryptsetup.isEmpty(), "Install cryptsetup to run the LUKS tests.");
    }

    void packet()
    {
        int pair[2];
        QCOMPARE(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), 0);
        Luks::Credentials out, in;
        QVERIFY(!in.receive(-1));
        QVERIFY(!in.receive(pair[1]));
        for (int n : {1, int(sizeof(out)) + 1}) {
            QCOMPARE(send(pair[0], QByteArray(n, 'x').constData(), n, 0), n);
            QVERIFY(!in.receive(pair[1]));
        }
        QVERIFY(out.sendTo(pair[0]) && !in.receive(pair[1]));
        QVERIFY(out.sendTo(pair[0]) && in.receive(pair[1], true));
        memset(out.current, 'x', sizeof(out.current));
        QVERIFY(out.sendTo(pair[0]) && !in.receive(pair[1]));
        out.current[4096] = 0;
        QVERIFY(out.sendTo(pair[0]) && in.receive(pair[1]));
        QCOMPARE(strlen(in.current), 4096u);
        close(pair[0]);
        close(pair[1]);
    }

    void headers_data()
    {
        QTest::addColumn<QString>("type");
        QTest::newRow("one") << QString("luks1");
        QTest::newRow("two") << QString("luks2");
    }

    void headers()
    {
        QFETCH(QString, type);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Luks::Volume v{dir.filePath("disk"), "d04a3bf1-9a39-42d7-9814-4c0404479402", {}};
        QFile image(v.path);
        QVERIFY(image.open(QIODevice::WriteOnly) && image.resize(64 * 1024 * 1024));
        image.close();
        auto format = [&] {
            QProcess proc;
            proc.start(cryptsetup, {"luksFormat", "--type", type, "--uuid", v.uuid,
                       "--batch-mode", "--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000", "--key-file", "-", v.path});
            proc.write("one");
            proc.closeWriteChannel();
            QVERIFY(proc.waitForFinished() && proc.exitCode() == 0);
        };
        format();
        if (type == "luks2") {
            crypt_device *cd = nullptr;
            QCOMPARE(crypt_init(&cd, QFile::encodeName(v.path).constData()), 0);
            QCOMPARE(crypt_load(cd, CRYPT_LUKS2, nullptr), 0);
            crypt_pbkdf_type fast{"pbkdf2", "sha256", 0, 1000, 0, 0, CRYPT_PBKDF_NO_BENCHMARK};
            QCOMPARE(crypt_set_pbkdf_type(cd, &fast), 0);
            QCOMPARE(crypt_keyslot_add_by_passphrase(cd, 1, "one", 3, "one", 3), 1);
            QCOMPARE(crypt_keyslot_set_priority(cd, 1, CRYPT_SLOT_PRIORITY_PREFER), 0);
            QCOMPARE(crypt_token_json_set(cd, 0, R"({"type":"pse-test","keyslots":["1"]})"), 0);
            // A shared slot must not become removable just because its second token is valid.
            const QByteArray token = R"({"type":"systemd-fido2","keyslots":["1"],"fido2-credential":"AQID","fido2-salt":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=","fido2-rp":"io.systemd.cryptsetup","fido2-up-required":true,"fido2-uv-required":false)";
            QCOMPARE(crypt_token_json_set(cd, 1, (token + "}").constData()), 1);
            QCOMPARE(crypt_token_json_set(cd, 2, (token + R"(,"fido2-clientPin-required":true})").constData()), 2);
            QCOMPARE(crypt_token_json_set(cd, 3, (token + R"(,"fido2-clientPin-required":false})").constData()), 3);
            crypt_free(cd);
        }
        Luks::Credentials keys;
        strcpy(keys.current, "one");
        auto info = [&] { return Luks::inspect(v, dir.path()); };
        auto run = [&](QString action, bool fresh = true) {
            return Luks::apply(v, dir.path(), info()["stamp"].toString(), action, 0, -1, keys, [=] { return fresh; });
        };
        QVERIFY(info()["tpmIds"].toStringList().isEmpty());
        QVERIFY(info()["tpmUnknown"].toStringList().isEmpty());
        const auto methods = info();
        QCOMPARE(methods["fidoIds"].toStringList(), type == "luks2" ? QStringList({"2","3"}) : QStringList());
        QCOMPARE(methods["fidoPins"].toStringList(), type == "luks2" ? QStringList{"2"} : QStringList());
        QCOMPARE(methods["fidoUnknown"].toStringList(), type == "luks2" ? QStringList{"1"} : QStringList());
        QVERIFY(methods["fidoRemove"].toStringList().isEmpty());
        v.offline = true;
        QVERIFY(Luks::apply(v, dir.path(), methods["stamp"].toString(), "fido-remove", 0, 3, keys, [] { return true; }).contains("changed"));
        QVERIFY(Luks::apply(v, dir.path(), methods["stamp"].toString(), "tpm-enroll", 0, 4, keys, [] { return true; }).contains("changed"));
        QVERIFY(!run("fido-enroll").contains("verified"));
        QCOMPARE(info()["stamp"], methods["stamp"]);
        v.offline = false;
        QCOMPARE(info()["tokenSpace"].toBool(), type == "luks2");
        QVERIFY(run("tpm-enroll").contains("changed"));
        QVERIFY(run("boot-enroll").contains("changed"));
        v.root = true;
        v.bootIssue = "Missing startup image";
        QCOMPARE(info()["bootIssue"].toString(), v.bootIssue);
        QVERIFY(run("boot-enroll").contains("changed"));
        v.offline = true;
        QVERIFY(run("unlock").contains("changed"));
        v.root = v.offline = false;
        v.bootIssue.clear();
        QVERIFY(run("backup").contains("verified"));
        const auto list = info()["backups"].toStringList();
        QCOMPARE(list.size(), 1);
        QFile backup(dir.filePath("pse-header-" + v.uuid + "-" + list.first()));
        QVERIFY(!(backup.permissions() & (QFile::ReadGroup | QFile::ReadOther)));
        QVERIFY(keys.generate());
        QCOMPARE(strlen(keys.replacement), 39u);
        QVERIFY(run("add").contains("verified"));
        Luks::Credentials later;
        strcpy(later.current, keys.replacement);
        auto check = [&](const char *pass, int expected) {
            QProcess proc;
            proc.start(cryptsetup, {"open", "--test-passphrase", "--key-file", "-", v.path});
            proc.write(pass);
            proc.closeWriteChannel();
            QVERIFY(proc.waitForFinished() && proc.exitStatus() == QProcess::NormalExit);
            QCOMPARE(proc.exitCode(), expected);
        };
        check(keys.current, 0);
        check(later.current, 0);
        QVERIFY(run("backup").contains("verified"));
        QCOMPARE(info()["backups"].toStringList().size(), 2);
        QVERIFY(info()["backups"].toStringList().first() != list.first());
        memset(keys.replacement, 0, sizeof(keys.replacement));
        strcpy(keys.replacement, qPrintable(list.first()));
        QVERIFY(run("restore").contains("closed"));
        v.offline = true;
        QVERIFY(run("restore", false).contains("changed"));
        strcpy(keys.current, "two");
        auto result = run("restore");
        QVERIFY2(result.contains("does not match"), qPrintable(result));
        QCOMPARE(info()["usable"].toStringList().size(), 2);
        strcpy(keys.current, "one");
        result = run("restore");
        QVERIFY2(result.contains("restored and"), qPrintable(result));
        QCOMPARE(info()["usable"].toStringList(), QStringList{"0"});
        check(keys.current, 0);
        check(later.current, 2);
        QVERIFY(run("backup").contains("verified"));
        QCOMPARE(info()["backups"].toStringList().size(), 2);
        QCOMPARE(info()["backups"].toStringList().first(), list.first());
        format();
        QVERIFY(run("restore").contains("volume key"));
        QVERIFY(backup.open(QIODevice::WriteOnly));
        backup.close();
        QVERIFY(run("restore").contains("backup has changed"));
    }

    void automaticRepair_data()
    {
        QTest::addColumn<int>("size");
        QTest::addColumn<bool>("primary");
        QTest::newRow("secondary") << 16384 << false;
        QTest::newRow("primary-large") << 65536 << true;
    }

    void automaticRepair()
    {
        QFETCH(int, size);
        QFETCH(bool, primary);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Luks::Volume v{dir.filePath("disk"), "d04a3bf1-9a39-42d7-9814-4c0404479402", {}};
        QFile disk(v.path);
        QVERIFY(disk.open(QIODevice::WriteOnly) && disk.resize(64 * 1024 * 1024));
        disk.close();
        QProcess format;
        format.start(cryptsetup, {"luksFormat", "--type", "luks2", "--uuid", v.uuid,
                     "--luks2-metadata-size", QString::number(size), "--batch-mode", "--pbkdf", "pbkdf2",
                     "--pbkdf-force-iterations", "1000", "--key-file", "-", v.path});
        format.write("one");
        format.closeWriteChannel();
        QVERIFY(format.waitForFinished() && format.exitCode() == 0);
        const auto offset = primary ? 0 : size;
        const auto damage = [&](int pos) {
            QVERIFY(disk.open(QIODevice::ReadWrite) && disk.seek(pos));
            QCOMPARE(disk.write("\0", 1), 1);
            disk.close();
        };
        const auto read = [&] {
            if (!disk.open(QIODevice::ReadOnly))
                return QByteArray{};
            auto data = disk.read(2 * size);
            disk.close();
            return data;
        };
        const auto inspect = [&] { return Luks::inspect(v, dir.path()); };
        const auto healthy = read();
        QVERIFY(!healthy.isEmpty() && inspect()["notice"].toString().isEmpty());
        QCOMPARE(read(), healthy);
        damage(offset + 4096);
        auto info = inspect();
        QCOMPARE(info["version"].toString(), "LUKS2");
        QVERIFY(info["notice"].toString().contains("repaired"));
        const auto fixed = read();
        QVERIFY(fixed.mid(offset + 104, 64) != healthy.mid(offset + 104, 64));
        QCOMPARE(fixed.mid(size - offset, size), healthy.mid(size - offset, size));
        QVERIFY(inspect()["notice"].toString().isEmpty());
        QCOMPARE(read(), fixed);

        Luks::Credentials keys;
        strcpy(keys.current, "one");
        auto stamp = info["stamp"].toString();
        const auto verify = [&] { return Luks::apply(v, dir.path(), stamp, "verify", 0, -1, keys, [] { return true; }); };
        QVERIFY(verify().contains("verified"));
        damage(offset + 4096);
        const auto stale = verify();
        QVERIFY2(stale.contains("repaired") && stale.contains("changed"), qPrintable(stale));
        stamp = inspect()["stamp"].toString();
        QVERIFY(!verify().contains("repaired"));
        damage(offset + 4096);
        const auto actual = v.uuid;
        v.uuid = "00000000-0000-0000-0000-000000000000";
        info = inspect();
        QVERIFY(!info.contains("stamp") && info["notice"].toString().contains("repaired"));
        v.uuid = actual;
        damage(offset + 4096);
        const auto damaged = read();
        if (geteuid() != 0) {
            QVERIFY(disk.setPermissions(QFileDevice::ReadOwner));
            QVERIFY(inspect()["notice"].toString().isEmpty());
            QCOMPARE(read(), damaged);
            QVERIFY(disk.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        }
        damage(4096);
        damage(size + 4096);
        QVERIFY(inspect().isEmpty());
    }

    void exhaustedStorage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Luks::Volume volume{dir.filePath("small"), "d04a3bf1-9a39-42d7-9814-4c0404479402", {}};
        QFile image(volume.path);
        QVERIFY(image.open(QIODevice::WriteOnly) && image.resize(64 * 1024 * 1024));
        image.close();
        QProcess format;
        format.start(cryptsetup, {"luksFormat", "--type", "luks2", "--uuid", volume.uuid,
                     "--batch-mode", "--key-size", "512", "--luks2-keyslots-size", "252k", "--pbkdf", "pbkdf2",
                     "--pbkdf-force-iterations", "1000", "--key-file", "-", volume.path});
        format.write("one");
        format.closeWriteChannel();
        QVERIFY(format.waitForFinished() && format.exitCode() == 0);
        const auto info = Luks::inspect(volume, dir.path());
        QCOMPARE(info["usable"].toStringList(), QStringList{"0"});
        QVERIFY(info["available"].toStringList().isEmpty());
        QCOMPARE(Luks::inspect(volume, dir.path())["stamp"], info["stamp"]);
        Luks::Credentials keys;
        strcpy(keys.current, "one");
        strcpy(keys.replacement, "two");
        QVERIFY(Luks::apply(volume, dir.path(), info["stamp"].toString(), "add", 0, -1, keys,
                            [] { return true; }).contains("free slot"));
        QCOMPARE(QDir(dir.path()).entryList({"pse-luks-*"}).size(), 0);
    }

    void bootRecovery()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Luks::Volume v{dir.filePath("boot"), "d04a3bf1-9a39-42d7-9814-4c0404479402", {}, false, true};
        QFile file(v.path);
        QVERIFY(file.open(QIODevice::WriteOnly) && file.resize(64 * 1024 * 1024));
        file.close();
        QProcess format;
        format.start(cryptsetup, {"luksFormat", "--type", "luks2", "--uuid", v.uuid,
                     "--batch-mode", "--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000", "--key-file", "-", v.path});
        format.write("one");
        format.closeWriteChannel();
        QVERIFY(format.waitForFinished() && format.exitCode() == 0);
        crypt_device *cd = nullptr;
        QCOMPARE(crypt_init(&cd, QFile::encodeName(v.path).constData()), 0);
        QCOMPARE(crypt_load(cd, nullptr, nullptr), 0);
        crypt_pbkdf_type argon{"argon2id", nullptr, 0, 4, 32768, 1, CRYPT_PBKDF_NO_BENCHMARK};
        QCOMPARE(crypt_set_pbkdf_type(cd, &argon), 0);
        QCOMPARE(crypt_keyslot_add_by_passphrase(cd, 1, "one", 3, "two", 3), 1);
        crypt_pbkdf_type fast{"pbkdf2", "sha256", 0, 1000, 0, 0, CRYPT_PBKDF_NO_BENCHMARK};
        QCOMPARE(crypt_set_pbkdf_type(cd, &fast), 0);
        QCOMPARE(crypt_keyslot_add_by_passphrase(cd, 2, "one", 3, "hidden", 6), 2);
        QCOMPARE(crypt_keyslot_set_priority(cd, 2, CRYPT_SLOT_PRIORITY_IGNORE), 0);
        QCOMPARE(crypt_keyslot_set_encryption(cd, "aes-cbc-essiv:sha256", 32), 0);
        QCOMPARE(crypt_keyslot_add_by_passphrase(cd, 3, "one", 3, "four", 4), 3);
        crypt_free(cd);
        const auto inspect = [&] { return Luks::inspect(v, dir.path()); };
        auto info = inspect();
        QCOMPARE(info["recovery"].toStringList(), QStringList{"0"});
        Luks::Credentials keys;
        auto apply = [&](QString action, int slot, int survivor) {
            return Luks::apply(v, dir.path(), info["stamp"].toString(), action, slot, survivor, keys, [] { return true; });
        };
        strcpy(keys.current, "one");
        memset(keys.recovery, 'a', 255);
        QVERIFY(apply("remove", 1, 0).contains("254"));
        memset(keys.recovery, 0, sizeof(keys.recovery));
        strcpy(keys.replacement, "line\nbreak");
        QVERIFY(apply("add", 0, -1).contains("254"));
        keys.replacement[0] = 0;
        strcpy(keys.recovery, "two");
        QVERIFY(apply("remove", 0, 1).contains("startup"));
        strcpy(keys.replacement, "new");
        QVERIFY(apply("change", 0, 1).contains("startup"));
        strcpy(keys.recovery, "four");
        QVERIFY(apply("change", 0, 3).contains("startup"));
        QCOMPARE(inspect(), info);
        v.boot.reset();
        info = inspect();
        QVERIFY(apply("change", 0, 3).contains("startup"));
        v.boot = false;
        QVERIFY(apply("change", 0, 3).contains("changed"));
        info = inspect();
        QCOMPARE(info["recovery"].toStringList(), (QStringList{"0", "1", "3"}));
        strcpy(keys.recovery, "two\r");
        QVERIFY(apply("change", 0, 1).contains("single line"));
        strcpy(keys.recovery, "four");
        strcpy(keys.replacement, "line\nbreak");
        QVERIFY(apply("change", 0, 3).contains("single line"));
        strcpy(keys.replacement, "hidden");
        QVERIFY(apply("change", 0, 3).contains("already"));
        keys.recovery[0] = 0;
        QVERIFY(apply("add", 0, -1).contains("already"));
        QCOMPARE(inspect(), info);
        QCOMPARE(crypt_init(&cd, QFile::encodeName(v.path).constData()), 0);
        QCOMPARE(crypt_load(cd, nullptr, nullptr), 0);
        QCOMPARE(crypt_set_pbkdf_type(cd, &fast), 0);
        QCOMPARE(crypt_keyslot_add_by_passphrase(cd, 4, "one", 3, "hidden", 6), 4);
        crypt_free(cd);
        info = inspect();
        strcpy(keys.current, "hidden");
        strcpy(keys.recovery, "one");
        keys.replacement[0] = 0;
        const auto removed = apply("remove", 4, 0);
        QVERIFY2(removed.contains("still unlocks") && removed.contains("2."), qPrintable(removed));
        QVERIFY(inspect()["available"].toStringList().contains("4"));
        QVERIFY(inspect()["reserved"].toStringList().join(",").contains("Slot 2"));
    }

    void lifecycle_data()
    {
        QTest::addColumn<QString>("format");
        QTest::newRow("legacy") << QString("luks1");
        QTest::newRow("modern") << QString("luks2");
    }

    void lifecycle()
    {
        QFETCH(QString, format);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Luks::Volume volume{dir.filePath("volume"), "d04a3bf1-9a39-42d7-9814-4c0404479402", "original"};
        QFile image(volume.path);
        QVERIFY(image.open(QIODevice::WriteOnly) && image.resize(64 * 1024 * 1024));
        image.close();
        auto inspect = [&] { return Luks::inspect(volume, dir.path()); };
        QVERIFY(inspect().isEmpty());
        auto run = [&](QStringList args, QByteArray key) {
            QProcess process;
            process.start(cryptsetup, args + QStringList{"--key-file", "-", volume.path});
            process.write(key);
            process.closeWriteChannel();
            return process.waitForFinished(90000) && process.exitStatus() == QProcess::NormalExit && !process.exitCode();
        };
        QVERIFY(run({"luksFormat", "--uuid", volume.uuid, "--type", format, "--batch-mode",
                     "--pbkdf", "pbkdf2", "--pbkdf-force-iterations", "1000"}, "one"));
        auto accepts = [&](int n, QByteArray key) {
            return run({"open", "--test-passphrase", "--key-slot", QString::number(n)}, key);
        };
        auto info = inspect();
        QCOMPARE(info["version"].toString(), format.toUpper());
        QVERIFY(info["notice"].toString().isEmpty());
        volume.boot = true;
        QCOMPARE(inspect()["recovery"].toStringList(), QStringList{"0"});
        volume.boot = false;
        QCOMPARE(info["usable"].toStringList(), QStringList{"0"});
        QCOMPARE(info["available"].toStringList().size(), format == "luks1" ? 7 : 31);
        QVERIFY(info["bits"].toInt() > 0 && !info["cipher"].toString().isEmpty());

        Luks::Credentials keys;
        int checks = 0, interrupt = -1;
        auto apply = [&](QString action, int slot = 0, int recovery = -1) {
            checks = 0;
            return Luks::apply(volume, dir.path(), info["stamp"].toString(), action, slot, recovery, keys,
                               [&] { return ++checks != interrupt; });
        };
        strcpy(keys.current, "bad");
        QVERIFY(apply("verify").contains("Could not"));
        strcpy(keys.current, "one");
        QVERIFY(apply("verify").contains("verified"));
        strcpy(keys.recovery, "one");
        QVERIFY(apply("remove", 0, 0).contains("independent"));
        keys.recovery[0] = 0;
        strcpy(keys.replacement, "one");
        QVERIFY(apply("add").contains("already"));
        strcpy(keys.replacement, "two");
        volume.dependencies = "different";
        QVERIFY(apply("add").contains("changed"));
        volume.dependencies = "original";
        auto result = apply("add");
        QVERIFY2(result.contains("verified"), qPrintable(result));
        QVERIFY(apply("add").contains("changed"));
        QVERIFY(accepts(1, "two") && accepts(0, "one"));
        info = inspect();
        strcpy(keys.recovery, "bad");
        QVERIFY(apply("change", 0, 1).contains("different"));
        strcpy(keys.recovery, "two");
        QVERIFY(apply("change", 0, 1).contains("already"));
        strcpy(keys.replacement, "three");
        QVERIFY(apply("change", 0, 1).contains("verified"));
        QVERIFY(!accepts(0, "one") && accepts(2, "three") && accepts(1, "two"));
        info = inspect();
        strcpy(keys.current, "three");
        keys.replacement[0] = 0;
        volume.pinned = true;
        QVERIFY(apply("remove", 2, 1).contains("independent"));
        volume.pinned = false;
        QVERIFY(apply("remove", 2, 1).contains("Removed"));
        QVERIFY(!accepts(2, "three") && accepts(1, "two"));
        QCOMPARE(QDir(dir.path()).entryList({"pse-luks-*"}).size(), 0);
        info = inspect();
        strcpy(keys.current, "two");
        keys.recovery[0] = 0;
        strcpy(keys.replacement, "four");
        QVERIFY(apply("add", 1).contains("verified"));
        info = inspect();
        strcpy(keys.recovery, "four");
        strcpy(keys.replacement, "five");
        interrupt = 2;
        QVERIFY(apply("change", 1, 0).contains("could not be confirmed"));
        QVERIFY(accepts(0, "four") && accepts(1, "two") && accepts(2, "five"));
        const auto backups = QDir(dir.path()).entryList({"pse-luks-*"});
        QCOMPARE(backups.size(), 1);
        const auto path = dir.filePath(backups.first());
        QVERIFY(QFileInfo(path + "/header").size() > 0 && QFile::exists(path + "/operation"));
        QVERIFY(!(QFileInfo(path).permissions() & (QFile::ReadGroup | QFile::ReadOther)));

        crypt_device *cd = nullptr;
        QCOMPARE(crypt_init(&cd, QFile::encodeName(volume.path).constData()), 0);
        QCOMPARE(crypt_load(cd, nullptr, nullptr), 0);
        if (format == "luks2") {
            QCOMPARE(crypt_token_json_set(cd, 0, R"({"type":"pse-test","keyslots":["1"]})"), 0);
            QVERIFY(inspect()["reserved"].toStringList().join(",").contains("tokens 0"));
            QVERIFY(!inspect()["usable"].toStringList().contains("1"));
        } else {
            crypt_pbkdf_type fast{"pbkdf2", "sha256", 0, 1000, 0, 0, CRYPT_PBKDF_NO_BENCHMARK};
            QCOMPARE(crypt_set_pbkdf_type(cd, &fast), 0);
            for (int slot = 3; slot < 8; ++slot)
                QCOMPARE(crypt_keyslot_add_by_passphrase(cd, slot, "two", 3, "six", 3), slot);
            info = inspect();
            QVERIFY(apply("change", 1, 0).contains("free slot"));
        }
        crypt_free(cd);
    }
};

QTEST_GUILESS_MAIN(LuksTest)
#include "luks_test.moc"
