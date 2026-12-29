// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "snapshot.h"
#include <KLocalizedString>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSaveFile>
#include <QTimer>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {
const QString state = "/var/lib/plasma-system-extensions/";
const QString table = "/etc/fstab";
const QString cache = "/sys/module/zswap/parameters/enabled";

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

bool replace(const QString &path, const QByteArray &bytes, const QByteArray &before = {})
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.flush()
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
            || !run("/usr/sbin/blkid", {"-p", "-o", "value", "-s", "UUID", target.path}, target.spec.mid(5).toUtf8()))
            return false;
    } else if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 077))
        return false;
    return run("/usr/sbin/blkid", {"-p", "-o", "value", "-s", "TYPE", target.path}, "swap");
}

QString execute(const Setup &setup, const Target &target, int size, bool active, bool boot, int priority, int bootPriority, int zswap)
{
    const bool restart = target.active && (!active || target.priority != priority);
    const bool changeCache = setup.compression != zswap;
    const auto path = QFile::encodeName(target.path);
    if (!setup.view["block"].toString().isEmpty() || priority < -1 || priority > 32767 || bootPriority < -1 || bootPriority > 32767
        || (changeCache && (setup.compression < 0 || zswap < 0 || zswap > 1))
        || (target.create ? (!active || size < 1 || size > setup.limit) : size != 0))
        return i18n("Invalid or unavailable swap settings. Refresh and check available space.");
    if (target.protectedResume && (restart || (target.boot && !boot)))
        return i18n("Cannot retire a possible resume target. Check Hibernation.");
    if (restart && !canStopSwap(setup.available, target.used))
        return i18n("Not enough available RAM to stop swap safely. Close applications and refresh.");
    if (!target.create && !validExisting(target))
        return i18n("Cannot confirm the swap signature, identity or ownership.");
    const auto updated = startupTable(setup, target, boot, bootPriority);
    const bool edit = updated != setup.fstab;
    struct stat st {};
    if (edit && boot && !active && !target.active && target.number.isEmpty())
        return i18n("Activate this file now to verify it before changing startup settings.");
    if (edit && (lstat("/etc/fstab", &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid
                 || st.st_gid || (st.st_mode & 0022) || listxattr("/etc/fstab", nullptr, 0) != 0))
        return i18n("Cannot safely preserve the startup file’s ownership or attributes.");
    if (mkdir(QFile::encodeName(state), 0700) && errno != EEXIST)
        return i18n("Cannot create a recovery directory.");
    if (lstat("/var/lib/plasma-system-extensions", &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 077)
        || QFile::exists(state + "pending"))
        return i18n("Check the recovery directory for an unfinished change before retrying.");
    if (!matches(table, setup.fstab) || (edit && !replace(state + "fstab.before", setup.fstab))
        || !replace(state + "pending", path + "\n" + QByteArray::number(target.active) + " "
                    + QByteArray::number(target.priority) + " " + QByteArray::number(setup.compression) + "\n"))
        return i18n("Startup settings changed or the backup failed. Refresh and try again.");

    bool created = false, subvolume = false, stopped = false, started = false, written = false, cached = false;
    auto apply = [&]() -> bool {
        if (target.create) {
            if (setup.filesystem == "btrfs") {
                if (!run("/usr/bin/btrfs", {"subvolume", "create", "/pse-swap"}))
                    return false;
                subvolume = true;
                if (chmod("/pse-swap", 0755))
                    return false;
                created = true;
                if (!run("/usr/bin/btrfs", {"filesystem", "mkswapfile", "--size", QString::number(size) + "G", target.path})
                    || !run("/usr/bin/btrfs", {"inspect-internal", "map-swapfile", "-r", target.path}))
                    return false;
            } else {
                const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (fd < 0)
                    return false;
                created = true;
                const auto error = posix_fallocate(fd, 0, qint64(size) << 30);
                close(fd);
                if (error || !run("/usr/sbin/mkswap", {target.path}))
                    return false;
            }
            if (!validExisting(target))
                return false;
        }
        if (restart) {
            if (!stopSwap(target.path))
                return false;
            stopped = true;
        }
        if (active && (!target.active || restart)) {
            if (!activate(path, priority))
                return false;
            started = true;
        }
        if (changeCache && !compression(zswap, cached))
            return false;
        if (!verify(target.path, active, priority))
            return false;
        if (edit) {
            if (!replace(table, updated, setup.fstab))
                return false;
            written = true;
        }
        return matches(table, updated);
    };
    if (apply()) {
        if (!QFile::remove(state + "pending"))
            return i18n("Applied. Check the recovery journal before the next change.");
        return {};
    }
    bool restored = !written || replace(table, setup.fstab, updated);
    if (cached && !matches(cache, setup.compression ? "Y\n" : "N\n"))
        restored &= compression(setup.compression, cached);
    if (started)
        restored &= stopSwap(target.path);
    if (stopped)
        restored &= activate(path, target.priority);
    if (created && restored && QFile::exists(target.path))
        restored = QFile::remove(target.path);
    if (subvolume && restored)
        restored = run("/usr/bin/btrfs", {"subvolume", "delete", "/pse-swap"});
    if (restored && QFile::remove(state + "pending"))
        return i18n("The change failed. Previous settings were retained. Check disk space, swap support and startup settings.");
    return i18n("Recovery incomplete. Check active swap and /var/lib/plasma-system-extensions/pending with an administrator before restarting.");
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
    QString Apply(QString stamp, int size, bool active, bool boot, int priority, int bootPriority, int zswap)
    {
        idle.start();
        const auto caller = message().service();
        auto authorize = [&](const QString &action) {
            return run("/usr/bin/pkcheck", {"--system-bus-name", caller, "--allow-user-interaction",
                                           "--action-id", "org.kde.plasmaswap." + action});
        };
        if (!authorize(size == 0 ? "configure" : "create")) {
            sendErrorReply(QDBusError::AccessDenied, i18n("Authorization denied. No settings changed."));
            return {};
        }
        Snapshot snapshot;
        scan(snapshot, Probe());
        auto setup = swapSetup(snapshot);
        if (setup.compression != zswap) {
            if (!authorize("compression")) {
                sendErrorReply(QDBusError::AccessDenied, i18n("Compression authorization denied. No settings changed."));
                return {};
            }
            Snapshot fresh;
            scan(fresh, Probe());
            setup = swapSetup(fresh);
        }
        if (!connection().interface()->isServiceRegistered(caller).value())
            return i18n("The requesting application closed.");
        for (const auto &t : setup.targets) {
            if (t.stamp == stamp && t.create == (size > 0))
                return execute(setup, t, size, active, boot, priority, bootPriority, zswap);
        }
        return i18n("Swap or startup settings changed. Refresh and review the new settings.");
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
