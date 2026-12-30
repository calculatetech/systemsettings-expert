// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "startup.h"
#include <KLocalizedString>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QtEndian>
#include <archive.h>
#include <archive_entry.h>
#include <memory>
#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace {
QString loaderValue(const QString &key)
{
    QFile file("/sys/firmware/efi/efivars/Loader" + key + "-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    auto data = file.readAll();
    if (data.size() < 8 || data.size() % 2 || !data.endsWith(QByteArray(2, 0)))
        return {};
    return QString::fromUtf16(reinterpret_cast<const char16_t *>(data.constData() + 4), data.size() / 2 - 3);
}

QByteArray artifact(const QString &path, const Device &esp)
{
    QFile file(path);
    struct stat st{};
    if (QFileInfo(path).canonicalFilePath() != path || !file.open(QIODevice::ReadOnly)
        || fstat(file.handle(), &st) || !S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022)
        || QString::number(major(st.st_dev)) + ":" + QString::number(minor(st.st_dev)) != esp.number
        || st.st_size <= 0 || st.st_size > 256 * 1024 * 1024)
        return {};
    auto bytes = file.readAll();
    return bytes.size() == st.st_size ? bytes : QByteArray{};
}

bool table(const QString &text, const QString &name, const QString &uuid)
{
    bool found = false;
    for (const auto &line : text.split('\n')) {
        const auto row = line.simplified();
        if (row.isEmpty() || row.startsWith('#'))
            continue;
        const auto fields = row.split(' ');
        if (found || fields.size() != 4 || fields[0] != name || fields[1] != "UUID=" + uuid || fields[2] != "none"
            || (fields[3] != "tpm2-device=auto" && fields[3] != "luks,tpm2-device=auto"))
            return false;
        found = true;
    }
    return found;
}

bool arguments(const QString &options, const QString &name, const QString &uuid)
{
    auto words = options.simplified().split(' ');
    if (!words.removeOne("root=/dev/mapper/" + name))
        return false;
    words.removeOne("rd.luks.uuid=luks-" + uuid);
    for (const auto &word : words)
        if (word != "rw" && word != "ro" && word != "quiet" && word != "console=ttyS0")
            return false;
    return true;
}
QJsonObject selectedEntry()
{
    QProcess process;
    process.start("/usr/bin/bootctl", {"list", "--json=short"});
    if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit || process.exitCode())
        return {};
    const auto entries = QJsonDocument::fromJson(process.readAllStandardOutput()).array();
    QJsonObject selected;
    for (const auto &entry : entries) {
        const auto item = entry.toObject();
        if (!item["isSelected"].toBool() && !item["isDefault"].toBool())
            continue;
        if (!selected.isEmpty() || !item["isSelected"].toBool() || !item["isDefault"].toBool()
            || !item["isReported"].toBool() || item["type"] != "type1" || item["source"] != "esp" || item["root"] != "/boot")
            return {};
        selected = item;
    }
    return selected;
}

QString inspectImage(const QByteArray &image, const QString &name, const Luks::Volume &volume)
{
    const auto invalid = i18n("Cannot confirm TPM unlock and passphrase fallback in this startup image. Check the dracut modules and embedded crypttab.");
    // Compare the critical early userspace components with the installed system.
    // A package upgrade can leave an older, incompatible copy in the image.
    const QString lib = "usr/lib/x86_64-linux-gnu/";
    const QString units = "usr/lib/systemd/system/";
    const auto moduleDir = "usr/lib/modules/" + QSysInfo::kernelVersion() + "/";
    const auto modulesPath = moduleDir + "kernel/";
    const QString rules = "usr/lib/udev/rules.d/";
    const auto shared = QDir("/" + lib + "systemd").entryList({"libsystemd-shared-*.so"}, QDir::Files);
    if (shared.size() != 1)
        return invalid;
    QSet<QString> required{lib + "systemd/" + shared.first(), lib + "systemd/" + QString(shared.first()).replace("-shared-", "-core-"),
                           "usr/bin/kmod", "usr/bin/udevadm", "usr/sbin/dmsetup", units + "sockets.target",
                           units + "systemd-udevd.service", units + "systemd-udev-trigger.service",
                           units + "systemd-udevd.service.d/syscall-architecture.conf",
                           units + "systemd-udevd-control.socket", units + "systemd-udevd-kernel.socket",
                           modulesPath + "drivers/md/dm-crypt.ko.xz", modulesPath + "drivers/md/dm-mod.ko.xz",
                           modulesPath + "crypto/xts.ko.xz", modulesPath + "fs/ext4/ext4.ko.xz",
                           modulesPath + "fs/mbcache.ko.xz", modulesPath + "fs/jbd2/jbd2.ko.xz", modulesPath + "lib/crc16.ko.xz",
                           "usr/lib/initrd-release", units + "initrd.target", units + "basic.target", units + "sysinit.target",
                           "usr/lib/systemd/systemd", "usr/lib/systemd/systemd-executor",
                           "usr/lib/systemd/system-generators/systemd-fstab-generator",
                           "usr/bin/systemd-cryptsetup", "usr/bin/systemd-tty-ask-password-agent",
                           "usr/lib/systemd/system-generators/systemd-cryptsetup-generator", units + "cryptsetup.target",
                           units + "systemd-ask-password-console.path", units + "systemd-ask-password-console.service",
                           lib + "cryptsetup/libcryptsetup-token-systemd-tpm2.so"};
    // Include the disk and its controller. Built-in drivers have no module initstate.
    QDir disk(QFileInfo("/sys/class/block/" + volume.path.section('/', -1)).canonicalFilePath());
    if (!disk.path().startsWith("/sys/devices/"))
        return invalid;
    QMap<QString, QString> drivers;
    while (disk.path() != "/sys/devices") {
        const auto module = QFileInfo(disk.filePath("driver/module")).canonicalFilePath();
        if (!module.isEmpty() && QFileInfo::exists(module + "/initstate")) {
            QFile alias(disk.filePath("modalias"));
            if (!alias.open(QIODevice::ReadOnly))
                return invalid;
            const auto id = QString::fromLatin1(alias.readAll().trimmed());
            if (id.isEmpty() || id.startsWith('-'))
                return invalid;
            drivers.insert(module.section('/', -1), id);
        }
        if (!disk.cdUp())
            return invalid;
    }
    // Ask the installed kmod to resolve the same drivers using each set of indexes.
    // --show-depends never loads modules. Ignore the host's modprobe configuration.
    QTemporaryDir lookup;
    const auto base = lookup.path() + "/" + moduleDir.mid(4);
    const auto empty = lookup.filePath("empty");
    if (!lookup.isValid() || !QDir().mkpath(base) || !QDir().mkdir(empty)
        || !QFile::link("/" + modulesPath.chopped(1), base + "kernel"))
        return invalid;
    const auto resolve = [&](const QString &root, const QString &name) {
        QProcess process;
        process.start("/usr/sbin/modprobe", {"--show-depends", "--ignore-install", "-C", empty, "-d", root, "--", name});
        if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit || process.exitCode()
            || !process.readAllStandardError().isEmpty())
            return QStringList{};
        QStringList paths;
        const auto prefix = "insmod " + root + "/" + moduleDir.mid(4);
        const auto lines = QString::fromUtf8(process.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
        for (const auto &line : lines) {
            if (!line.startsWith(prefix + "kernel/") || line.contains("../"))
                return QStringList{};
            paths.append(moduleDir + line.mid(prefix.size()).section(' ', 0, 0));
        }
        return paths;
    };
    QMap<QString, QStringList> expected;
    for (const auto &name : QStringList{"dm_crypt", "ext4", "xts"} + drivers.keys()) {
        const auto paths = resolve("/", name);
        if (paths.isEmpty())
            return invalid;
        for (const auto &path : paths)
            required.insert(path);
        expected.insert(drivers.value(name, name), paths);
    }
    required.insert(moduleDir + "modules.dep.bin");
    required.insert(moduleDir + "modules.alias.bin");
    required.insert(moduleDir + "modules.softdep");
    const QSet<QString> storageRules{"50-udev-default.rules", "55-dm.rules", "60-persistent-storage.rules",
                                     "60-persistent-storage-dm.rules", "80-drivers.rules", "95-dm-notify.rules", "99-systemd.rules"};
    for (const auto &file : storageRules)
        required.insert(rules + file);
    QMap<QString, QString> links{{"init", "usr/lib/systemd/systemd"},
                                 {"usr/lib/systemd/systemd-udevd", "../../bin/udevadm"}, {"usr/sbin/modprobe", "../bin/kmod"},
                                 {units + "sysinit.target.wants/systemd-udev-trigger.service", "../systemd-udev-trigger.service"},
                                 {units + "sysinit.target.wants/systemd-udevd.service", "../systemd-udevd.service"},
                                 {units + "sockets.target.wants/systemd-udevd-control.socket", "../systemd-udevd-control.socket"},
                                 {units + "sockets.target.wants/systemd-udevd-kernel.socket", "../systemd-udevd-kernel.socket"},
                                 {"etc/initrd-release", "../usr/lib/initrd-release"},
                                 {"lib", "usr/lib"}, {"lib64", "usr/lib64"},
                                 {"usr/lib64/ld-linux-x86-64.so.2", "../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"},
                                 {units + "default.target", "initrd.target"},
                                 {"usr/lib/systemd/systemd-cryptsetup", "../../bin/systemd-cryptsetup"},
                                 {units + "sysinit.target.wants/cryptsetup.target", "../cryptsetup.target"},
                                 {units + "sysinit.target.wants/systemd-ask-password-console.path", "../systemd-ask-password-console.path"}};
    // Runtime dependencies of the Debian 13 amd64 generator, console agent, systemd and token provider.
    for (const auto *soname : {"ld-linux-x86-64.so.2", "libacl.so.1", "libapparmor.so.1", "libaudit.so.1", "libblkid.so.1",
                               "libc.so.6", "libcap-ng.so.0", "libcap.so.2", "libcrypt.so.1", "libcrypto.so.3",
                               "libdevmapper.so.1.02.1", "libjson-c.so.5", "libm.so.6", "libmount.so.1", "libpam.so.0",
                               "libpcre2-8.so.0", "libseccomp.so.2", "libselinux.so.1", "libudev.so.1", "libuuid.so.1",
                               "libz.so.1", "libzstd.so.1", "libcryptsetup.so.12", "libkmod.so.2", "liblzma.so.5",
                               "libtss2-esys.so.0", "libtss2-sys.so.1", "libtss2-mu.so.0",
                               "libtss2-rc.so.0", "libtss2-tcti-device.so.0"}) {
        const auto target = QFileInfo("/" + lib + soname).canonicalFilePath();
        if (!target.startsWith("/" + lib))
            return invalid;
        if (target != "/" + lib + soname)
            links.insert(lib + soname, QFileInfo(target).fileName());
        required.insert(target.mid(1));
    }
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    auto *a = reader.get();
    archive_read_support_format_cpio(a);
    archive_read_support_filter_zstd(a);
    archive_read_support_filter_gzip(a);
    if (archive_read_open_memory(a, image.constData(), image.size()) != ARCHIVE_OK)
        return invalid;

    bool crypttab = false, dracut = false;
    QSet<QString> seen;
    archive_entry *entry;
    int result;
    while ((result = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (archive_format(a) != ARCHIVE_FORMAT_CPIO_SVR4_NOCRC && archive_format(a) != ARCHIVE_FORMAT_CPIO_SVR4_CRC)
            return invalid;
        const auto path = QDir::cleanPath(QString::fromUtf8(archive_entry_pathname(entry)));
        if (path == "scripts/functions")
            return i18n("This page cannot configure startup unlock with initramfs-tools. Keep using your current unlock method.");
        const bool override = path.startsWith("etc/systemd/") || path.startsWith("run/systemd/")
            || path.startsWith("usr/local/lib/systemd/") || (path.startsWith(units) && path.contains(".d/"));
        // Both console password units are conditional on Plymouth being absent.
        if (seen.contains(path) || path.contains("plymouth") || path.startsWith("etc/cmdline.d/") || path == "etc/cmdline"
            || (path.contains("/udev/rules.d/") && !path.startsWith(rules) && storageRules.contains(path.section('/', -1)))
            || (override && path.contains("systemd-udev") && path != units + "systemd-udevd.service.d/syscall-architecture.conf")
            || (override && (path.endsWith("/systemd-fstab-generator") || path.contains("cryptsetup") || path.contains("ask-password")
                             || path.contains("/service.d/") || path.contains("/path.d/") || path.contains("/target.d/") || path.contains("/socket.d/")
                             || path.contains("/systemd-.") || path.contains("/systemd-ask-")
                             || path.endsWith("/default.target") || path.endsWith("/initrd.target")
                             || path.endsWith("/sockets.target") || path.endsWith("/basic.target") || path.endsWith("/sysinit.target")
                             || path.contains(".target.d/"))))
            return invalid;
        seen.insert(path);
        if (path.endsWith("/modprobe.d") && archive_entry_filetype(entry) != AE_IFDIR)
            return invalid;
        if (path.contains("/modprobe.d/") && path.endsWith(".conf")) {
            if (path != "usr/lib/modprobe.d/systemd.conf" && path != "usr/lib/modprobe.d/aliases.conf"
                && path != "usr/lib/modprobe.d/fbdev-blacklist.conf")
                return invalid;
            required.insert(path);
        }
        if (links.contains(path)) {
            if (QString::fromUtf8(archive_entry_symlink(entry)) != links.take(path))
                return invalid;
            continue;
        }
        if (path != "etc/crypttab" && path != "usr/lib/dracut/modules.txt" && !required.remove(path))
            continue;
        const auto size = archive_entry_size(entry);
        if (archive_entry_filetype(entry) != AE_IFREG || size <= 0 || size > 16 * 1024 * 1024)
            return invalid;
        QByteArray data(size, Qt::Uninitialized);
        if (archive_read_data(a, data.data(), size) != size)
            return invalid;
        if (path == moduleDir + "modules.dep.bin" || path == moduleDir + "modules.alias.bin" || path == moduleDir + "modules.softdep") {
            QFile index(base + path.section('/', -1));
            if (!index.open(QIODevice::WriteOnly | QIODevice::NewOnly) || index.write(data) != size || !index.flush())
                return invalid;
        } else if (path == "usr/lib/initrd-release") {
            if (!data.split('\n').contains("ID=dracut"))
                return invalid;
        } else if (path == "etc/crypttab")
            crypttab = table(QString::fromUtf8(data), name, volume.uuid);
        else if (path == "usr/lib/dracut/modules.txt") {
            const auto modules = data.split('\n');
            dracut = !modules.contains("plymouth") && modules.contains("systemd-cryptsetup") && modules.contains("crypt") && modules.contains("tpm2-tss");
        } else {
            QFile installed("/" + path);
            if (!installed.open(QIODevice::ReadOnly) || installed.readAll() != data
                || (QFileInfo(installed).isExecutable() && !(archive_entry_perm(entry) & 0100)))
                return invalid;
        }
    }
    if (result != ARCHIVE_EOF || !required.isEmpty() || !links.isEmpty() || !crypttab || !dracut
        || archive_filter_bytes(a, -1) != image.size())
        return invalid;
    for (auto it = expected.cbegin(); it != expected.cend(); ++it)
        if (resolve(lookup.path() + "/", it.key()) != it.value())
            return invalid;
    return {};
}
}

QString Luks::checkBoot(const Snapshot &s, const Device &root, Volume &volume)
{
    const auto &e = s.evidence;
    const auto name = root.path.section('/', -1);
    if (!e.resume.error.isEmpty() || e.resume.text.trimmed() != "0:0" || !e.initResume.error.isEmpty()
        || !e.initResume.text.trimmed().isEmpty() || e.commandLine.text.contains("resume="))
        return i18n("Startup unlock needs a system without a hibernation resume device.");
    const auto id = loaderValue("DevicePartUUID").toLower();
    const auto *esp = s.resolve("PARTUUID=" + id);
    if (id.isEmpty() || !esp || esp->fs != "vfat" || esp->type != "part" || !esp->mounts.contains("/boot")
        || s.loopBacked(esp) || !loaderValue("Info").startsWith("systemd-boot "))
        return i18n("Startup unlock needs systemd-boot with its EFI partition mounted at /boot.");
    if (!QRegularExpression("^[a-zA-Z0-9_-]+$").match(name).hasMatch() || root.path != "/dev/mapper/" + name
        || !table(e.crypttab.text, name, volume.uuid))
        return i18n("Check /etc/crypttab. Startup unlock needs a single system drive entry with tpm2-device=auto and passphrase fallback.");

    const auto entry = selectedEntry();
    const auto version = QSysInfo::kernelVersion();
    const auto kernel = "/vmlinuz-" + version;
    const auto image = "/initrd.img-" + version;
    const auto options = entry["options"].toString().simplified();
    if (entry["linux"] != kernel || entry["initrd"].toArray() != QJsonArray{image}
        || !arguments(options, name, volume.uuid) || entry["cmdline"] != options
        || e.commandLine.text.simplified() != "initrd=\\" + image.mid(1) + " " + options)
        return i18n("Check bootctl list. The running and default entries must use the same kernel, system drive and single startup image.");

    const auto config = artifact(entry["path"].toString(), *esp);
    const auto linuxImage = artifact("/boot" + kernel, *esp);
    const auto initrd = artifact("/boot" + image, *esp);
    // The x86 boot protocol stores the version string relative to the setup header.
    if (config.isEmpty() || initrd.isEmpty() || !linuxImage.startsWith("MZ") || linuxImage.mid(0x202, 4) != "HdrS"
        || linuxImage.size() < 0x10200
        || !linuxImage.sliced(0x200 + qFromLittleEndian<quint16>(linuxImage.constData() + 0x20e)).startsWith(version.toLatin1() + " "))
        return i18n("Cannot read the boot entry, kernel or startup image on the EFI partition.");
    for (const auto *bytes : {&config, &linuxImage, &initrd})
        volume.dependencies += QCryptographicHash::hash(*bytes, QCryptographicHash::Sha256);
    return inspectImage(initrd, name, volume);
}
