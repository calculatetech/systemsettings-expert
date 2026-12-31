// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "sleep.h"
#include "startup.h"
#include <QDBusUnixFileDescriptor>
#include <QDataStream>
#include <KLocalizedString>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QTimer>
#include <QTemporaryDir>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {
const QString state = "/var/lib/plasma-system-extensions/";
const QString table = "/etc/fstab";
const auto &cache = zswapParameter;

bool run(const QString &program, QStringList args, QByteArray expected = {})
{
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.start(program, args);
    if (!process.waitForFinished(-1) || process.exitStatus() != QProcess::NormalExit || process.exitCode())
        return false;
    return expected.isEmpty() || process.readAllStandardOutput().trimmed() == expected;
}

bool matches(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.readAll() == bytes && file.error() == QFile::NoError;
}

ZswapBoot currentRule()
{
    Evidence e;
    Probe::readZswap(e);
    return e.zswap;
}

bool stageFile(QSaveFile &file, const QByteArray &bytes)
{
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
}

bool replace(const QString &path, const QByteArray &bytes, const QByteArray &before = {})
{
    QSaveFile file(path);
    if (!stageFile(file, bytes)
        || ((path == table || path == Sleep::policy) && QFileInfo::exists(path) && !preserveAttributes(path, file.handle()))
        || fsync(file.handle()) || (path == table && !matches(table, before)) || !file.commit())
        return false;
    return true;
}

bool compression(int value, bool &changed)
{
    if (!matches(cache, value ? "N\n" : "Y\n"))
        return false;
    QFile file(cache);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Unbuffered) || file.write(value ? "1" : "0", 1) != 1)
        return false;
    changed = true;
    file.close();
    return matches(cache, value ? "Y\n" : "N\n");
}

bool activate(const QByteArray &path, int priority)
{
    return ::swapon(path, priority < 0 ? 0 : SWAP_FLAG_PREFER | priority) == 0;
}

bool stopSwap(const QString &path)
{
    return enoughMemoryToStop(path, Probe::activity()) && ::swapoff(QFile::encodeName(path)) == 0;
}

bool verify(const QString &path, bool active, int priority)
{
    Snapshot after;
    scan(after, Probe());
    const auto area = after.swaps.value(path);
    return after.activityKnown && area.active == active
        && (!active || qMax(-1, area.priority.toInt()) == priority);
}

QByteArray selinuxType(const QByteArray &path)
{
    char context[4097] {};
    if (lgetxattr(path, "security.selinux", context, sizeof(context) - 1) <= 0)
        return {};
    return QByteArray(context).split(':').value(2);
}

bool validExisting(const Target &target)
{
    const auto path = QFile::encodeName(target.path);
    struct stat st {};
    if (stat(path, &st) || st.st_uid)
        return false;
    if (target.spec.startsWith("UUID=")) {
        const QDir holders(QString("/sys/dev/block/%1:%2/holders").arg(major(st.st_rdev)).arg(minor(st.st_rdev)));
        if (!S_ISBLK(st.st_mode) || target.number != QString("%1:%2").arg(major(st.st_rdev)).arg(minor(st.st_rdev))
            || !holders.exists() || !holders.isReadable()
            || !holders.isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot)
            || !run(storageTool("/sbin/blkid"), {"-p", "-o", "value", "-s", "UUID", target.path}, target.spec.mid(5).toUtf8()))
            return false;
    } else if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 077))
        return false;
    return run(storageTool("/sbin/blkid"), {"-p", "-o", "value", "-s", "TYPE", target.path}, "swap");
}

// Keep the old boot files until both generators have succeeded.
class BootUpdate
{
    struct Backup {
        QString path, saved;
        std::optional<QByteArray> expected;
        struct stat written {};
        std::optional<QByteArray> label;

        static std::optional<QByteArray> fileLabel(int fd)
        {
            constexpr char key[] = "security.selinux";
            char attributes[sizeof(key)];
            const auto length = flistxattr(fd, attributes, sizeof(attributes));
            if (!length)
                return QByteArray();
            if (length != sizeof(key) || memcmp(attributes, key, sizeof(key)))
                return std::nullopt;
            char context[4096];
            const auto n = fgetxattr(fd, key, context, sizeof(context));
            if (n <= 0)
                return std::nullopt;
            return QByteArray(context, n);
        }

        bool prepareRule(QSaveFile &file, const ZswapBoot &rule, const QByteArray &data)
        {
            if (!stageFile(file, data))
                return false;
            const int fd = file.handle();
            if (fchmod(fd, rule.mode) || (rule.line >= 0 && !preserveAttributes(path, fd)) || fstat(fd, &written))
                return false;
            // Check inherited attributes and record our own inode before publishing it.
            label = fileLabel(fd);
            return label && !written.st_uid && !written.st_gid && written.st_mode == (S_IFREG | mode_t(rule.mode)) && !fsync(fd);
        }

        bool unchanged() const
        {
            if (!expected)
                return true;
            struct stat st {};
            if (lstat(QFile::encodeName(path), &st))
                return errno == ENOENT && expected->isNull();
            QFile file(path);
            // A relabel can leave both contents and ctime unchanged.
            return !expected->isNull() && S_ISREG(st.st_mode) && !st.st_uid && !st.st_gid && st.st_nlink == 1
                && st.st_dev == written.st_dev && st.st_ino == written.st_ino && st.st_mode == written.st_mode
                && st.st_ctim.tv_sec == written.st_ctim.tv_sec && st.st_ctim.tv_nsec == written.st_ctim.tv_nsec
                && file.open(QIODevice::ReadOnly) && fileLabel(file.handle()) == label
                && file.readAll() == *expected && file.error() == QFile::NoError;
        }
    };
    QList<Backup> backups;
public:
    bool save(const QString &path)
    {
        const auto saved = state + "boot-" + QString::number(backups.size());
        struct stat st {};
        const bool exists = !lstat(QFile::encodeName(path), &st);
        if ((!exists && errno != ENOENT) || (exists && (!S_ISREG(st.st_mode) || st.st_uid || st.st_nlink != 1
            || (path == Sleep::policy && (st.st_gid || (st.st_mode & 07111) || !preserveAttributes(path)))
            || (st.st_mode & 0022) || !run("/usr/bin/cp", {"-aT", "--remove-destination", path, saved}))))
            return false;
        QFile record(state + "pending");
        if (!record.open(QIODevice::Append) || record.write((path + " " + (exists ? saved : "-") + "\n").toUtf8()) < 0
            || !record.flush() || fsync(record.handle()))
            return false;
        backups << Backup{path, exists ? saved : QString()};
        return true;
    }

    bool writeZswap(const ZswapBoot &rule, int requested)
    {
        if (rule.stamp.isEmpty() || (rule.line >= 0 && !preserveAttributes(rule.path)) || !save(rule.path))
            return false;
        const bool remove = requested == -1 && rule.removable;
        const auto data = rule.updated(requested);
        auto &backup = backups.last();
        QSaveFile file(rule.path);
        if ((!remove && !backup.prepareRule(file, rule, data)) || currentRule().stamp != rule.stamp
            || !(remove ? QFile::remove(rule.path) : file.commit())) {
            backups.removeLast();
            return false;
        }
        backup.expected = remove ? QByteArray() : data.isEmpty() ? QByteArray("") : data;
        if (!remove) {
            // Linking the temporary file changes ctime.
            struct stat st {};
            if (lstat(QFile::encodeName(rule.path), &st))
                return false;
            backup.written.st_ctim = st.st_ctim;
        }
        return backup.unchanged();
    }

    bool restore()
    {
        bool ok = true;
        for (auto it = backups.crbegin(); it != backups.crend(); ++it) {
            if (!it->unchanged()) {
                ok = false;
                continue;
            }
            if (it->saved.isEmpty())
                ok &= !QFile::exists(it->path) || QFile::remove(it->path);
            else {
                const auto temp = it->path + ".pse-restore";
                ok &= !QFileInfo::exists(temp) && run("/usr/bin/cp", {"-aT", it->saved, temp})
                    && rename(QFile::encodeName(temp), QFile::encodeName(it->path)) == 0;
            }
        }
        return ok;
    }

    bool verifyImage(const QString &image, const QByteArray &init)
    {
        QTemporaryDir unpack(state + "verify-XXXXXX");
        if (!unpack.isValid() || !run("/usr/bin/unmkinitramfs", {image, unpack.path()}))
            return false;
        const QString conf = "/conf/conf.d/zz-plasma-resume";
        return matches(unpack.path() + "/main" + conf, init) || matches(unpack.path() + conf, init);
    }

    static bool writeSetting(const QString &file, const QByteArray &data)
    {
        const bool existing = QFileInfo::exists(file);
        return replace(file, data) && (existing || chmod(QFile::encodeName(file), 0644) == 0) && matches(file, data);
    }

    bool writePolicy(bool enabled, int minutes, const QString &mode)
    {
        const auto data = Sleep::policyConfig(enabled, minutes, mode).toUtf8() + '\n';
        if (!matches(Sleep::policy, data)) {
            const auto dir = "/etc/systemd/sleep.conf.d";
            if ((!QFileInfo::exists(dir) && (mkdir(dir, 0755) || chmod(dir, 0755))) || !save(Sleep::policy)
                || !writeSetting(Sleep::policy, data))
                return false;
        }
        Snapshot fresh;
        scan(fresh, Probe());
        const auto applied = Sleep::settings(fresh);
        return applied["policyOnly"].toBool() && applied["error"].toString().isEmpty()
            && applied["enabled"] == enabled && applied["suspendFirst"] == (enabled && minutes != 0)
            && applied["minutes"] == minutes && applied["mode"] == mode;
    }

    bool write(const Target &target, int minutes, const QString &mode)
    {
        const bool enable = !target.path.isEmpty();
        quint64 pages = 0;
        if (enable) {
            Snapshot fresh;
            scan(fresh, Probe());
            const auto area = fresh.swaps.value(target.path);
            if (!area.active || !area.pages || !area.device || area.device->uuid != target.uuid || target.uuid.isEmpty()
                || area.device != fresh.resolve("UUID=" + target.uuid) || area.size < fresh.memory.value("MemTotal")
                || fresh.volatileSwap(area) || !validExisting(target))
                return false;
            pages = *area.pages;
        }
        const auto grub = Sleep::bootConfig(target.path, target.uuid, pages).toUtf8() + '\n';
        const auto init = Sleep::initConfig(target.uuid).toUtf8() + '\n';
        const auto policy = Sleep::sleepConfig(enable, minutes, mode).toUtf8() + '\n';
        const QString config = "/boot/grub/grub.cfg";
        auto kernels = QDir("/boot").entryList({"initrd.img-*"}, QDir::Files);
        kernels.removeIf([](const QString &name) { return !QFileInfo("/boot/vmlinuz-" + name.mid(11)).isFile(); });
        if (matches(Sleep::grub, grub) && matches(Sleep::init, init) && matches(Sleep::policy, policy)
            && !kernels.isEmpty() && verifyGrub(config, grub)
            && std::ranges::all_of(kernels, [&](const QString &kernel) { return verifyImage("/boot/" + kernel, init); }))
            return true;
        for (const auto dir : {"/etc/default/grub.d", "/etc/systemd/sleep.conf.d"}) {
            if (!QFileInfo::exists(dir) && (mkdir(dir, 0755) || chmod(dir, 0755)))
                return false;
        }
        if (kernels.isEmpty())
            return false;
        for (const auto &file : {Sleep::grub, Sleep::init, Sleep::policy}) {
            if (!save(file))
                return false;
        }
        if (!save(config))
            return false;
        if (!writeSetting(Sleep::grub, grub) || !writeSetting(Sleep::init, init) || !writeSetting(Sleep::policy, policy))
            return false;
        for (const auto &kernel : kernels) {
            const auto version = kernel.mid(11);
            const auto image = "/boot/" + kernel;
            if (!save(image) || !run("/usr/sbin/update-initramfs", {"-u", "-k", version})
                || !verifyImage(image, init))
                return false;
        }
        if (!run("/usr/sbin/update-grub", {}))
            return false;
        return verifyGrub(config, grub) && Probe().collect().sleepError.isEmpty();
    }

    bool verifyGrub(const QString &config, const QByteArray &grub)
    {
        QFile file(config);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        const auto args = grub.split('\n')[1].split(' ').mid(1).join(' ').chopped(1);
        bool found = false;
        bool foreign = false;
        for (const auto &line : file.readAll().split('\n')) {
            const auto entry = line.simplified();
            if (entry == "### BEGIN /etc/grub.d/30_os-prober ###")
                foreign = true;
            if (entry == "### END /etc/grub.d/30_os-prober ###")
                foreign = false;
            if (foreign)
                continue;
            if (entry.startsWith("linux ") && entry.contains("/vmlinuz-")) {
                if (Sleep::kernelArguments(QString::fromUtf8(entry)) != QString::fromUtf8(args).split(' '))
                    return false;
                found = true;
            }
        }
        return found && !foreign;
    }
};

QString execute(const Setup &setup, const Target &target, int size, bool active, bool boot, int priority, int bootPriority, int zswap,
                int minutes = -2, const QString &mode = {}, std::optional<int> startup = {})
{
    const bool cacheOnly = target.path.isEmpty() && minutes == -2;
    const bool resize = size && !target.create;
    const bool restart = target.active && (!active || resize || target.priority != priority);
    const QString output = resize ? target.path + ".replacement" : target.path;
    const auto parent = QFileInfo(target.path).path();
    const auto staged = QFile::encodeName(output);
    const auto path = QFile::encodeName(target.path);
    const auto exchange = [&] {
        // musl has no renameat2 wrapper.
        return syscall(SYS_renameat2, AT_FDCWD, path.constData(), AT_FDCWD, staged.constData(), RENAME_EXCHANGE) == 0;
    };
    const bool changeCache = setup.compression != zswap;
    if ((!cacheOnly && !setup.view["block"].toString().isEmpty()) || priority < -1 || priority > 32767 || bootPriority < -1 || bootPriority > 32767
        || (changeCache && (setup.compression < 0 || zswap < 0 || zswap > 1))
        || ((target.create || resize) ? (!active || size < 1 || size > setup.limit) : size != 0))
        return i18n("Invalid or unavailable swap settings. Refresh and check available space.");
    if (setup.view["protectAuto"].toInt() > (target.active || target.boot ? 1 : 0)
        && ((!target.active && active) || (!target.boot && boot)))
        return i18n("Sleep settings may depend on swap. Check Hibernation before adding another area.");
    if (target.protectedResume && !resize && (restart || (target.boot && !boot)))
        return i18n("Cannot retire a possible resume target. Check Hibernation.");
    if (restart && !canStopSwap(setup.available, target.used))
        return i18n("Not enough available RAM to stop swap safely. Close applications and refresh.");
    if (!path.isEmpty() && !target.create && !validExisting(target))
        return i18n("Cannot confirm the swap signature, identity or ownership.");
    if (resize && !preserveAttributes(target.path))
        return i18n("Cannot safely preserve the swap file’s attributes.");
    if (resize && (QFileInfo::exists(output) || QFileInfo(output).isSymLink()
        || (setup.filesystem == "btrfs" && (!btrfsIssue(parent).isEmpty()
            || !run(btrfsTool(), {"subvolume", "show", parent})))))
        return i18n("Check the swap directory and remove any conflict with the replacement path.");
    const auto updated = cacheOnly ? setup.fstab : startupTable(setup, target, boot, bootPriority);
    const bool edit = updated != setup.fstab;
    struct stat st {};
    if (edit && boot && !active && !target.active && target.number.isEmpty())
        return i18n("Activate this file now to verify it before changing startup settings.");
    if (edit && (lstat("/etc/fstab", &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid
                 || st.st_gid || (st.st_mode & 0022) || !preserveAttributes(table)))
        return i18n("Cannot safely preserve the startup file’s ownership or attributes.");
    if (mkdir(QFile::encodeName(state), 0700) && errno != EEXIST)
        return i18n("Cannot create a recovery directory.");
    if (lstat("/var/lib/plasma-system-extensions", &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 077)
        || QFile::exists(state + "pending"))
        return i18n("Check the recovery directory for an unfinished change before retrying.");
    if ((!cacheOnly && !matches(table, setup.fstab)) || (edit && !replace(state + "fstab.before", setup.fstab))
        || !replace(state + "pending", path + "\n" + QByteArray::number(target.active) + " "
                    + QByteArray::number(target.priority) + " " + QByteArray::number(setup.compression) + "\n"))
        return i18n("Startup settings changed or the backup failed. Refresh and try again.");

    bool created = false, subvolume = false, stopped = false, started = false, written = false, cached = false;
    BootUpdate bootUpdate;
    bool exchanged = false, labelFailed = false;
    auto apply = [&]() -> bool {
        if (startup && !bootUpdate.writeZswap(setup.zswap, *startup))
            return false;
        if (target.create || resize) {
            if (setup.filesystem == "btrfs") {
                if (!resize && !run(btrfsTool(), {"subvolume", "create", parent}))
                    return false;
                subvolume = !resize;
                if (!resize && chmod(QFile::encodeName(parent), 0755))
                    return false;
                // Btrfs can leave the new subvolume unlabeled, so logind cannot reach the file.
                const auto restorecon = resize ? QString() : btrfsRestorecon();
                if (!restorecon.isEmpty()) {
                    const bool labeled = run(restorecon, {parent});
                    const auto type = selinuxType(QFile::encodeName(parent));
                    if (!labeled || type.isEmpty() || type == "unlabeled_t") {
                        labelFailed = true;
                        return false;
                    }
                }
                created = true;
                if (!run(btrfsTool(), {"filesystem", "mkswapfile", "--size", QString::number(size) + "G", output})
                    || !run(btrfsTool(), {"inspect-internal", "map-swapfile", "-r", output}))
                    return false;
                if (!restorecon.isEmpty() && (!run(storageTool("/sbin/mkswap"), {output}) || selinuxType(staged) != "swapfile_t")) {
                    labelFailed = true;
                    return false;
                }
            } else {
                const int fd = open(staged, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (fd < 0)
                    return false;
                created = true;
                const auto error = posix_fallocate(fd, 0, qint64(size) << 30);
                close(fd);
                if (error || !run(storageTool("/sbin/mkswap"), {output}))
                    return false;
            }
            auto candidate = target;
            candidate.path = output;
            if (!validExisting(candidate) || QFileInfo(output).size() != (qint64(size) << 30))
                return false;
            if (resize) {
                QFile replacement(output);
                if (!replacement.open(QIODevice::ReadOnly) || !preserveAttributes(target.path, replacement.handle()) || fsync(replacement.handle()))
                    return false;
            }
        }
        if (restart) {
            if (!stopSwap(target.path))
                return false;
            stopped = true;
            if (resize) {
                if (!exchange())
                    return false;
                exchanged = true;
            }
        }
        if (active && (!target.active || restart)) {
            if (!activate(path, priority))
                return false;
            started = true;
        }
        if (changeCache && !compression(zswap, cached))
            return false;
        if (!cacheOnly && !verify(target.path, active, priority))
            return false;
        if (edit) {
            if (!replace(table, updated, setup.fstab))
                return false;
            written = true;
        }
        if (!cacheOnly && !matches(table, updated))
            return false;
        if (startup) {
            const auto confirmed = currentRule();
            if (confirmed.value != *startup || !matches(cache, zswap ? "Y\n" : "N\n")
                || (*startup >= 0 && (confirmed.path != setup.zswap.path || confirmed.stamp.isEmpty())))
                return false;
        }
        if (minutes >= -1) {
            const auto policy = setup.view["hibernation"].toMap();
            if (policy["policyOnly"].toBool()) {
                if (target.path.isEmpty())
                    return bootUpdate.writePolicy(false, policy["minutes"].toInt(),
                                                  policy["modeAvailable"].toBool() ? policy["mode"].toString() : QString());
                return bootUpdate.writePolicy(true, minutes, mode);
            }
            auto selected = target;
            if (target.create) {
                Snapshot fresh;
                scan(fresh, Probe());
                for (const auto &t : swapSetup(fresh).targets)
                    if (t.path == target.path && t.eligible)
                        selected = t;
                if (selected.create)
                    return false;
            }
            if (!bootUpdate.write(selected, minutes, mode))
                return false;
        }
        return true;
    };
    if (apply()) {
        if (exchanged && !QFile::remove(output))
            return i18n("The new swap is active. Check the retained file and recovery journal.");
        if (!QFile::remove(state + "pending"))
            return i18n("Applied. Check the recovery journal before the next change.");
        return {};
    }
    bool restored = bootUpdate.restore();
    restored &= !written || replace(table, setup.fstab, updated);
    if (cached && !matches(cache, setup.compression ? "Y\n" : "N\n"))
        restored &= compression(setup.compression, cached);
    const bool inactive = !started || stopSwap(target.path);
    const bool original = !exchanged || (inactive && exchange());
    restored &= inactive && original;
    if (stopped && original)
        restored &= activate(path, target.priority);
    if (created && restored && QFile::exists(output))
        restored = QFile::remove(output);
    if (subvolume && restored)
        restored = run(btrfsTool(), {"subvolume", "delete", parent});
    if (restored && QFile::remove(state + "pending")) {
        if (labelFailed)
            return i18n("Could not set SELinux labels for swap. Check policycoreutils and SELinux support in util-linux. Previous settings were retained.");
        return i18n("The change failed. Previous settings were retained. Check disk space, swap support and startup settings.");
    }
    return i18n("Recovery incomplete. Check active swap and /var/lib/plasma-system-extensions/pending with an administrator before restarting.");
}

Luks::Volume volumeFor(const QString &number, const QString &uuid, Luks::Startup &startup, bool creatingKey = false, bool securityKey = false)
{
    Snapshot s;
    scan(s, Probe());
    const auto &e = s.evidence;
    const auto *d = s.resolve("UUID=" + uuid);
    struct stat st;
    if (!d || uuid.isEmpty() || d->fs != "crypto_LUKS" || d->number != number
        || !d->kernel.startsWith("/dev/") || s.resolve(d->path) != d
        || lstat(QFile::encodeName(d->kernel).constData(), &st) || !S_ISBLK(st.st_mode) || st.st_uid
        || number != QString::number(major(st.st_rdev)) + ":" + QString::number(minor(st.st_rdev))
        || !e.blocks.error.isEmpty() || !e.commandLine.error.isEmpty() || !e.crypttab.error.isEmpty())
        return {};
    QByteArray context;
    QDataStream out(&context, QIODevice::WriteOnly);
    out << e.blocks.text << e.crypttab.text << e.commandLine.text << e.fstab.text << e.fstab.error
        << e.grub.text << e.grub.error << e.kernelCmdline.text << e.kernelCmdline.error;
    Luks::Volume volume{d->kernel, uuid, context, s.fixedSlot(*d), s.suppliesBoot(*d)};
    startup.plan(s, *d, volume);
    if (securityKey)
        Luks::probeSecurityKey(volume);
    QDataStream stamp(&volume.dependencies, QIODevice::Append);
    // A new key is checked byte for byte during enrollment. Existing keys must match inspection.
    stamp << volume.root << volume.bootIssue << startup.action << volume.offline << (creatingKey ? QByteArray() : startup.keyIdentity);
    return volume;
}
}

class Service : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.PlasmaSwap")
    QTimer idle;
public:
    Service()
    {
        connect(&idle, &QTimer::timeout, qApp, &QCoreApplication::quit);
        idle.start(60000);
    }

public Q_SLOTS:
    QByteArray InspectSystem()
    {
        idle.start();
        if (!allowed("inspect"))
            return {};
        Snapshot snapshot;
        scan(snapshot, Probe{Probe::Display});
        // Only the presentation model crosses the bus. Evidence includes private configuration.
        QJsonObject view;
        const auto pages = makePages(snapshot, true);
        for (auto it = pages.cbegin(); it != pages.cend(); ++it)
            view.insert(it.key(), QJsonArray::fromVariantList(it.value()));
        view.insert("setup", QJsonObject::fromVariantMap(swapSetup(snapshot).view));
        return QJsonDocument(view).toJson(QJsonDocument::Compact);
    }

    QVariantMap ManageLuks(QString number, QString uuid)
    {
        return inspectDrive(number, uuid, false, true);
    }

    QVariantMap InspectLuks(QString number, QString uuid)
    {
        return inspectDrive(number, uuid, false);
    }

    QVariantMap InspectSecurityKey(QString number, QString uuid)
    {
        return inspectDrive(number, uuid, true);
    }

private:
    QVariantMap inspectDrive(const QString &number, const QString &uuid, bool securityKey, bool manage = false)
    {
        idle.start();
        if (!allowed("luks.inspect", manage))
            return {};
        Luks::Startup startup;
        auto info = Luks::inspect(volumeFor(number, uuid, startup, false, securityKey), "/var/lib");
        if (info.contains("stamp")) {
            info.insert("startup", startup.summary);
            info.insert("toggle", startup.action);
            info.insert("newKey", startup.enroll);
        }
        return info;
    }

public Q_SLOTS:
    QString Credential(QString number, QString uuid, QString stamp, QString action, int slot, int recovery,
                       QDBusUnixFileDescriptor socket)
    {
        idle.start();
        const bool manage = QStringList{"verify", "add", "change", "remove", "backup", "restore", "start", "stop"}.contains(action);
        if (!manage && !QStringList{"boot-pin", "boot-enroll", "boot-remove", "tpm-enroll", "tpm-pin", "tpm-remove", "tpm-unlock",
                         "fido-enroll", "fido-remove", "fido-unlock", "unlock"}.contains(action))
            return i18n("Unknown passphrase action.");
        if (!allowed("luks." + action, manage))
            return {};
        Luks::Credentials keys;
        if (!keys.receive(socket.fileDescriptor(), action == "tpm-unlock" || action == "fido-unlock"))
            return i18n("Cannot read the passphrases. No changes were made.");
        Luks::Startup startup;
        const bool fido = action.startsWith("fido-");
        const auto volume = volumeFor(number, uuid, startup, false, fido);
        const auto current = [&] {
            Luks::Startup fresh;
            return volumeFor(number, uuid, fresh, action == "start" && startup.enroll, fido) == volume && connection().interface()->isServiceRegistered(message().service()).value();
        };
        if (action == "start" || action == "stop") {
            if (action != startup.action)
                return i18n("Startup settings changed. Refresh and check the volume.");
            return startup.apply(volume, stamp, slot, keys, current);
        }
        return Luks::apply(volume, "/var/lib", stamp, action, slot, recovery, keys, current);
    }

    QString Apply(QString stamp, int size, bool active, bool boot, int priority, int bootPriority, int zswap)
    {
        if (stamp.isEmpty())
            return i18n("Swap or startup settings changed. Refresh and review the new settings.");
        return applySwap(stamp, size, active, boot, priority, bootPriority, zswap);
    }

    QString ApplyZswap(QString stamp, int size, bool active, bool boot, int priority, int bootPriority,
                       int zswap, QString startupStamp, int startup)
    {
        if (zswap < 0 || zswap > 1 || startup < -1 || startup > 1
            || (startupStamp.isEmpty() && (startup != -1 || !stamp.isEmpty()))
            || (stamp.isEmpty() && (size || active || boot || priority != -1 || bootPriority != -1)))
            return i18n("Invalid or unavailable swap settings. Refresh and check available space.");
        return applySwap(stamp, size, active, boot, priority, bootPriority, zswap, startupStamp, startup);
    }
    QString Review(QString stamp)
    {
        idle.start();
        if (!allowed("review"))
            return {};
        Snapshot fresh;
        scan(fresh, Probe());
        const auto setup = swapSetup(fresh);
        const auto policy = setup.view["hibernation"].toMap();
        if (!policy["error"].toString().isEmpty() || !policy["supported"].toBool()
            || !setup.view["block"].toString().isEmpty()) {
            sendErrorReply(QDBusError::Failed, i18n("Cannot verify boot or sleep settings. Refresh and review the new settings."));
            return {};
        }
        for (const auto &target : setup.targets) {
            if (stamp == target.stamp && target.eligible && validExisting(target)) {
                const auto area = fresh.swaps.value(target.path);
                if (area.pages)
                    return QString::number(*area.pages);
            }
        }
        sendErrorReply(QDBusError::Failed, i18n("Cannot verify the current resume target. Refresh and try again."));
        return {};
    }

    QString Resize(QString stamp, int size)
    {
        idle.start();
        if (!allowed("resize"))
            return {};
        Snapshot fresh;
        scan(fresh, Probe());
        auto setup = swapSetup(fresh);
        for (const auto &t : setup.targets) {
            if (t.stamp != stamp || !t.size || !t.active || size <= 0 || size == t.size)
                continue;
            if (t.protectedResume && (!t.repairable || size < setup.view["sleep"].toInt()))
                return i18n("Cannot safely replace the resume target. Check Hibernation.");
            if (t.protectedResume) {
                if (!allowed("hibernate"))
                    return {};
                Snapshot checked;
                scan(checked, Probe());
                const auto verified = swapSetup(checked);
                const auto policy = verified.view["hibernation"].toMap();
                for (const auto &current : verified.targets) {
                    if (current.stamp == stamp && current.repairable && current.size && current.active)
                        return execute(verified, current, size, true, current.boot, current.priority, current.bootPriority, verified.compression,
                                       policy["minutes"].toInt(), policy["mode"].toString());
                }
                break;
            }
            return execute(setup, t, size, true, t.boot, t.priority, t.bootPriority, setup.compression);
        }
        return i18n("Swap or startup settings changed. Refresh and review the new settings.");
    }

    QString Hibernate(QString stamp, QString area, int minutes, QString mode)
    {
        idle.start();
        if (!allowed("hibernate"))
            return {};
        Snapshot snapshot;
        scan(snapshot, Probe());
        auto setup = swapSetup(snapshot);
        bool create = false;
        for (const auto &t : setup.targets)
            create |= t.create && t.stamp == area;
        if (create && setup.view["hibernation"].toMap()["policyOnly"].toBool())
            return i18n("Cannot verify the current resume target. Refresh and try again.");
        if (create) {
            if (!allowed("create"))
                return {};
            Snapshot checked;
            scan(checked, Probe());
            setup = swapSetup(checked);
        }
        auto policy = setup.view["hibernation"].toMap();
        if (!area.isEmpty() && !policy["supported"].toBool())
            return policy.value("reason", policy.value("error")).toString();
        if (stamp != policy["stamp"].toString() || !policy["error"].toString().isEmpty()
            || minutes < (policy["policyOnly"].toBool() ? -1 : 0) || minutes > 1440
            || (minutes != 0 && !policy["suspend"].toBool())
            || (!mode.isEmpty() && !policy["modes"].toStringList().contains(mode))
            || !connection().interface()->isServiceRegistered(message().service()).value())
            return i18n("Cannot verify boot or sleep settings. Refresh and review the new settings.");
        if (policy["policyOnly"].toBool() && !area.isEmpty()) {
            const auto current = snapshot.swaps.value(policy["path"].toString());
            if (create || !current.active || !current.pages || QString::number(*current.pages) != policy["offset"])
                return i18n("Cannot verify the current resume target. Refresh and try again.");
            for (const auto &t : setup.targets)
                if (t.stamp == area && t.path == current.path && t.eligible && t.uuid == policy["uuid"])
                    return execute(setup, t, 0, true, true, t.priority, t.bootPriority, setup.compression, minutes, mode);
            return i18n("Cannot verify the current resume target. Refresh and try again.");
        }
        if (area.isEmpty() && policy["enabled"].toBool() && !minutes && mode.isEmpty())
            return execute(setup, {}, 0, false, false, -1, -1, setup.compression, 0, {});
        for (const auto &t : setup.targets) {
            if (t.stamp == area && policy["supported"].toBool()
                && (t.eligible || (create && t.create && !t.uuid.isEmpty() && !setup.view["zram"].toBool())))
                return execute(setup, t, t.create ? setup.view["sleep"].toInt() : 0, true, true,
                               t.priority, t.bootPriority, setup.compression, minutes, mode);
        }
        return i18n("No eligible resume area. Check Virtual Memory.");
    }

private:
    QString applySwap(const QString &stamp, int size, bool active, bool boot, int priority, int bootPriority,
                      int zswap, const QString &startupStamp = {}, int startup = -1)
    {
        idle.start();
        const bool global = stamp.isEmpty();
        const bool changeStartup = !startupStamp.isEmpty();
        if ((!global && !allowed(size == 0 ? "configure" : "create"))
            || ((global || changeStartup) && !allowed("compression")))
            return {};
        Snapshot snapshot;
        scan(snapshot, Probe());
        auto setup = swapSetup(snapshot);
        if (!global && !changeStartup && setup.compression != zswap) {
            if (!allowed("compression"))
                return {};
            Snapshot fresh;
            scan(fresh, Probe());
            setup = swapSetup(fresh);
        }
        if (!connection().interface()->isServiceRegistered(message().service()).value())
            return i18n("The requesting application closed.");
        const auto stale = i18n("Swap or startup settings changed. Refresh and review the new settings.");
        if (changeStartup && (setup.zswap.stamp != startupStamp || setup.zswap.value == startup))
            return stale;
        const std::optional<int> setting = changeStartup ? std::optional(startup) : std::nullopt;
        if (global)
            return !changeStartup && setup.compression == zswap ? stale
                : execute(setup, {}, 0, false, false, -1, -1, zswap, -2, {}, setting);
        for (const auto &t : setup.targets) {
            if (t.stamp == stamp && t.create == (size > 0))
                return execute(setup, t, size, active, boot, priority, bootPriority, zswap, -2, {}, setting);
        }
        return stale;
    }

    bool allowed(const QString &action, bool manage = false)
    {
        const auto caller = message().service();
        auto check = [&](const QString &id, bool interactive) {
            QStringList args{"--system-bus-name", caller, "--action-id", "org.kde.plasmaswap." + id};
            if (interactive)
                args << "--allow-user-interaction";
            QProcess process;
            process.setStandardInputFile(QProcess::nullDevice());
            process.start("/usr/bin/pkcheck", args);
            if (!process.waitForFinished(-1) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            return process.exitCode();
        };
        int result = check(action, !manage);
        // pkcheck returns 2 for a challenge. A specific denial must still win over a retained grant.
        if (manage && result == 2)
            result = check("luks.manage", true);
        if (result == 0 && connection().interface()->isServiceRegistered(caller).value())
            return true;
        sendErrorReply(QDBusError::AccessDenied, i18n("Authorization denied. No settings changed."));
        return false;
    }
};

int main(int argc, char **argv)
{
    umask(0077);
    QCoreApplication app(argc, argv);
    Service service;
    auto bus = QDBusConnection::systemBus();
    if (!bus.registerObject("/Swap", &service, QDBusConnection::ExportAllSlots)
        || !bus.registerService("org.kde.PlasmaSwap"))
        return 1;
    return app.exec();
}

#include "main.moc"
