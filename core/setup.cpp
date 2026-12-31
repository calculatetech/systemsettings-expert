// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "setup.h"
#include "snapshot.h"
#include "sleep.h"

#include <KLocalizedString>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStorageInfo>
#include <fnmatch.h>
#include <sys/stat.h>


namespace {
constexpr qint64 GiB = 1LL << 30;

QString identity(const QString &path, bool *denied = nullptr)
{
    struct stat st {};
    if (lstat(QFile::encodeName(path), &st)) {
        if (denied && (errno == EACCES || errno == EPERM))
            *denied = true;
        return {};
    }
    if (st.st_uid || (st.st_mode & 0022))
        return {};
    if (S_ISREG(st.st_mode) && (st.st_nlink != 1 || (st.st_mode & 0077)))
        return {};
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
        return {};
    return QString("%1:%2:%3").arg(st.st_dev).arg(st.st_ino).arg(S_ISREG(st.st_mode) ? st.st_size : 0);
}

QString fileIdentity(const QString &path, bool &denied)
{
    static const QRegularExpression filename(R"(^/[a-zA-Z0-9_./-]+\z)");
    if (!filename.match(path).hasMatch() || QDir::cleanPath(path) != path)
        return {};
    // Check each accessible parent before asking for access to a child.
    for (auto end = path.indexOf('/', 1); end >= 0; end = path.indexOf('/', end + 1))
        if (identity(path.left(end), &denied).isEmpty())
            return {};
    const auto id = identity(path, &denied);
    return !id.isEmpty() && QFileInfo(path).isFile() ? id : QString();
}

std::optional<bool> partitionSpace(const Evidence &e)
{
    if (!e.blocks.error.isEmpty())
        return std::nullopt;
    bool known = false, unknown = false;
    for (const auto &entry : QJsonDocument::fromJson(e.blocks.text.toUtf8()).object()["blockdevices"].toArray()) {
        const auto disk = entry.toObject();
        if (disk["type"] != "disk" || disk["pttype"] != "gpt")
            continue;
        const auto size = disk["size"].toInteger();
        bool invalid = size <= 0 || (disk.contains("children") && !disk["children"].isArray());
        QMap<qint64, qint64> regions;
        for (const auto &child : disk["children"].toArray()) {
            const auto part = child.toObject();
            const auto start = part["start"].toVariant().toLongLong();
            const auto bytes = part["size"].toInteger();
            if (part["type"] != "part" || start <= 0 || start > size / 512 || bytes <= 0
                || bytes > size - start * 512 || regions.contains(start * 512)) {
                invalid = true;
                break;
            }
            regions.insert(start * 512, bytes);
        }
        if (invalid) {
            unknown = true;
            continue;
        }
        known = true;
        qint64 end = 1 << 20;
        regions.insert(size - (1 << 20), 0);
        for (auto it = regions.begin(); it != regions.end(); ++it) {
            if (it.key() - end >= GiB)
                return true;
            end = qMax(end, it.key() + it.value());
        }
    }
    if (known && !unknown)
        return false;
    return std::nullopt;
}

bool readBoot(Target &t, const Swap &area, const QByteArray &table)
{
    if (area.managed || area.bootLines.size() > 1)
        return false;
    if (area.bootLines.isEmpty())
        return true;
    t.line = area.bootLines.first();
    const auto fields = table.split('\n').value(t.line).simplified().split(' ');
    if (fields.size() < 4 || fields[2] != "swap" || fields[3].startsWith('#'))
        return false;
    t.boot = true;
    bool seen = false;
    for (const auto &opt : fields[3].split(',')) {
        if (opt == "noauto" || opt == "auto")
            t.boot = opt == "auto";
        else if (opt.startsWith("pri=")) {
            bool ok;
            t.bootPriority = opt.mid(4).toInt(&ok);
            if (seen || !ok || t.bootPriority < -1 || t.bootPriority > 32767) {
                t.invalidPriority = true;
                t.bootPriority = -1;
            }
            seen = true;
        } else if (opt != "defaults" && opt != "sw" && opt != "nofail")
            return false;
    }
    return true;
}
}

void probeSetup(Evidence &e)
{
    const bool useVar = QStorageInfo("/").isReadOnly() || QFileInfo::exists("/run/ostree-booted");
    const QString base = useVar ? "/var" : "/";
    const QStorageInfo storage(base);
    e.rootFs = QString::fromLatin1(storage.fileSystemType());
    e.newBacking = QString::fromLocal8Bit(storage.device());
    e.rootIdentity = identity(base) + ":" + storage.device();
    e.freeBytes = storage.bytesAvailable();
    const bool btrfs = e.rootFs == "btrfs";
    const auto restorecon = btrfs ? btrfsRestorecon() : QString();
    e.newPath = QDir(base).filePath(btrfs ? "pse-swap/swapfile" : "pse.swap");
    const QFileInfo slot(btrfs ? QFileInfo(e.newPath).path() : e.newPath);
    if (!storage.isReady() || storage.isReadOnly() || storage.rootPath() != base || identity(base).isEmpty()
        || (!btrfs && e.rootFs != "ext4" && e.rootFs != "xfs")) {
        e.newPath.clear(); // Existing files are replaceable only at a supported location.
        e.fileIssue = i18n("A writable ext4, XFS or Btrfs filesystem is required at %1.", base);
    } else if (slot.exists() || slot.isSymLink())
        e.fileIssue = i18n("The reserved location is already in use.");
    else if (btrfs && !QFileInfo(btrfsTool()).isExecutable())
        e.fileIssue = i18n("Install btrfs-progs.");
    else if ((!btrfs || !restorecon.isEmpty()) && !QFileInfo(storageTool("/sbin/mkswap")).isExecutable())
        e.fileIssue = i18n("Install util-linux.");
    else if (!restorecon.isEmpty() && !QFileInfo(restorecon).isExecutable())
        e.fileIssue = i18n("Install policycoreutils to label the swap directory.");
    else if (btrfs)
        e.fileIssue = btrfsIssue(base);
    QFile fstab("/etc/fstab");
    if (fstab.open(QIODevice::ReadOnly)) {
        const auto bytes = fstab.readAll();
        if (fstab.error() == QFile::NoError && bytes.trimmed() == e.fstab.text.toUtf8())
            e.fstabBytes = bytes;
        else
            e.fstab.error = i18n("Startup settings changed. Refresh and try again.");
    } else if (e.fstab.error.isEmpty())
        e.fstab.error = i18n("Cannot read startup settings.");
    e.zramSupport = QFileInfo::exists("/sys/module/zram");
}

namespace {
const QString ruleDirectory = "/etc/tmpfiles.d/";
const QString ruleName = "90-plasma-zswap.conf";
const QString defaultRule = ruleDirectory + ruleName;
const QStringList lowerDirs{"/run/tmpfiles.d/", "/usr/local/lib/tmpfiles.d/", "/usr/lib/tmpfiles.d/", "/lib/tmpfiles.d/"};

bool tmpfilesRunsAtBoot(const QString &service)
{
    const auto lines = service.split('\n');
    const auto commands = lines.filter("ExecStart=");
    if (!lines.contains("LoadState=loaded") || !lines.contains("ActiveState=active") || service.contains("UnitFileState=masked")
        || lines.contains("NeedDaemonReload=yes") || commands.size() != 1 || commands.first().count("argv[]=") != 1)
        return false;
    const auto args = commands.first().section("argv[]=", 1).section(" ;", 0, 0).split(' ');
    return args.first().section('/', -1) == "systemd-tmpfiles" && args.contains("--boot") && args.contains("--create")
        && std::ranges::all_of(args.mid(1), [](const auto &arg) {
            return arg == "--create" || arg == "--boot" || arg == "--remove" || arg == "--exclude-prefix=/dev" || arg == "--graceful";
        });
}

bool targetsZswap(const QString &line)
{
    // tmpfiles allows quoted fragments, including spaces inside a glob.
    qsizetype i = 0;
    const auto field = [&] {
        while (i < line.size() && line.at(i).isSpace())
            ++i;
        QString value;
        QChar quote;
        for (; i < line.size(); ++i) {
            const auto c = line.at(i);
            if (c == '\\' && i + 1 < line.size()) {
                value += c;
                value += line.at(++i);
            } else if (quote.isNull() && c.isSpace())
                break;
            else if (quote.isNull() && (c == '"' || c == '\''))
                quote = c;
            else if (c == quote)
                quote = {};
            else
                value += c;
        }
        return value;
    };
    const auto verb = field();
    if (!verb.startsWith('w') && !verb.startsWith('F') && !(verb.startsWith('f') && verb.contains('+')) && !verb.contains('\\'))
        return false;
    auto target = field();
    // tmpfiles decodes numeric escapes before it matches globs.
    static const QRegularExpression numeric(R"(\\(x[\da-fA-F]{2}|u[\da-fA-F]{4}|U[\da-fA-F]{8}|[0-7]{3}))");
    for (auto m = numeric.match(target); m.hasMatch(); m = numeric.match(target, m.capturedStart() + 1)) {
        const auto code = m.capturedView(1);
        const auto c = code.front().isDigit() ? code.toUInt(nullptr, 8) : code.mid(1).toUInt(nullptr, 16);
        if (!c || c > 127)
            break;
        target.replace(m.capturedStart(), m.capturedLength(), QChar(ushort(c)));
    }
    if (target.contains('\\')) {
        static const QRegularExpression pattern(R"([\\*?\[{])");
        return zswapParameter.startsWith(QDir::cleanPath(target.left(target.indexOf(pattern))));
    }
    target = QDir::cleanPath(target);
    if (target.contains('{')) {
        // Match innermost brace alternatives without enumerating paths on disk.
        auto pattern = QRegularExpression::wildcardToRegularExpression(target);
        static const QRegularExpression group(R"(\\\{([^{}]*)\\\})");
        for (auto m = group.match(pattern); m.hasMatch(); m = group.match(pattern))
            pattern.replace(m.capturedStart(), m.capturedLength(), "(?:" + m.captured(1).replace(',', '|') + ')');
        return QRegularExpression(pattern).match(zswapParameter).hasMatch();
    }
    return fnmatch(QFile::encodeName(target), QFile::encodeName(zswapParameter), FNM_PATHNAME) == 0;
}
}

ZswapBoot zswapBoot(int compression, const Reading &rules, const Reading &service)
{
    ZswapBoot rule;
    if (!rules.error.isEmpty()) {
        rule.value = -2;
        rule.error = rules.error;
        return rule;
    }
    const auto conflict = i18n("Check for conflicting zswap rules in tmpfiles.d.");
    const auto unsafe = i18n("Cannot safely edit the zswap startup rule. Check the file and its permissions in /etc/tmpfiles.d.");
    // systemd can omit /dev/null masks from its listing. Only /run overrides vanish at boot.
    const QDir runtime(lowerDirs.first());
    for (const auto &name : runtime.entryList({"*.conf"}, QDir::Files | QDir::System | QDir::CaseSensitive)) {
        const QFileInfo persistent(ruleDirectory + name);
        if (persistent.exists() || persistent.isSymLink())
            continue;
        for (const auto &base : lowerDirs.mid(1)) {
            QFile lower(base + name);
            if (!lower.exists())
                continue;
            if (!lower.open(QIODevice::ReadOnly) || std::ranges::any_of(QString::fromUtf8(lower.readAll()).split('\n'), targetsZswap)
                || lower.error() != QFile::NoError)
                return {-2, {}, {}, conflict};
            break;
        }
    }
    QString source, entry;
    for (const auto &raw : rules.text.split('\n')) {
        const auto line = raw.trimmed();
        if (line.startsWith("# /")) {
            source = line.mid(2);
            continue;
        }
        if (!targetsZswap(line))
            continue;
        if (source.startsWith(lowerDirs.first()))
            return {-2, {}, {}, i18n("A temporary rule controls zswap. Check /run/tmpfiles.d.")};
        if (!entry.isEmpty())
            return {-2, {}, {}, conflict};
        entry = line;
        rule.path = source;
        auto fields = line.simplified().split(' ');
        if (fields.size() != 7 || (fields[0] != "w" && fields[0] != "w!")
            || fields[1] != zswapParameter || fields.mid(2, 4).join(' ') != "- - - -")
            return {-2, {}, {}, conflict};
        const auto flag = fields.last().toLower();
        if (flag == "1" || flag == "y" || flag == "on" || flag == "yes")
            rule.value = 1;
        else if (flag == "0" || flag == "n" || flag == "off" || flag == "no")
            rule.value = 0;
        else
            rule.value = -2;
    }
    if (!service.error.isEmpty() || !tmpfilesRunsAtBoot(service.text)) {
        rule.error = i18n("Zswap startup settings need systemd-tmpfiles-setup.service. Check that it runs at startup.");
        return rule;
    }
    static const QRegularExpression local(R"(^/etc/tmpfiles\.d/[a-zA-Z0-9_-][a-zA-Z0-9_.-]*\.conf\z)");
    const bool lower = std::ranges::any_of(lowerDirs, [](const auto &base) {
        const QFileInfo info(base + ruleName);
        return info.exists() || info.isSymLink();
    });
    if (entry.isEmpty())
        rule.path = defaultRule;
    if (!local.match(rule.path).hasMatch()) {
        rule.error = i18n("Another startup rule controls zswap. Check tmpfiles.d.");
        return rule;
    }
    const auto dir = QFileInfo(rule.path).path();
    if (identity("/etc").isEmpty() || identity(dir).isEmpty() || QStorageInfo(dir).isReadOnly()) {
        rule.error = unsafe;
        return rule;
    }
    struct stat st {};
    const bool exists = !lstat(QFile::encodeName(rule.path), &st);
    if (exists ? (!S_ISREG(st.st_mode) || st.st_uid || st.st_gid || st.st_nlink != 1 || (st.st_mode & 07133))
               : (!entry.isEmpty() || errno != ENOENT || lower)) {
        rule.error = unsafe;
        return rule;
    }
    if (exists) {
        rule.mode = st.st_mode & 0777;
        QFile file(rule.path);
        if (!file.open(QIODevice::ReadOnly)) {
            rule.error = unsafe;
            return rule;
        }
        rule.original = file.readAll();
        const auto lines = rule.original.split('\n');
        for (qsizetype i = 0; i < lines.size(); ++i) {
            // After a reset, insert before the preserved contents of the fixed file.
            if (entry.isEmpty() || lines[i].trimmed() == entry.toUtf8()) {
                rule.line = i;
                break;
            }
        }
        if (file.error() != QFile::NoError || rule.line < 0) {
            rule.error = unsafe;
            return rule;
        }
        rule.removable = rule.path == defaultRule && !lower && rule.mode == 0644 && rule.value >= 0
            && rule.original == ZswapBoot().updated(rule.value);
    }
    const auto id = QString("%1:%2:%3:%4:%5:%6").arg(st.st_dev).arg(st.st_ino).arg(st.st_mode).arg(st.st_ctim.tv_sec)
        .arg(st.st_ctim.tv_nsec).arg(compression);
    const auto material = rule.path.toUtf8() + '\0' + id.toUtf8() + '\0' + rule.original + char(rule.value) + char(rule.removable);
    rule.stamp = QString::fromLatin1(QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex());
    return rule;
}

QByteArray ZswapBoot::updated(int setting) const
{
    if (line < 0 || value == -1) {
        const auto row = "w! " + zswapParameter.toUtf8() + " - - - - " + QByteArray::number(setting) + '\n';
        return line < 0 ? "# Plasma System Extensions\n" + row : row + original;
    }
    if (setting < 0 && removable)
        return {};
    auto lines = original.split('\n');
    if (setting < 0)
        lines.removeAt(line);
    else {
        auto &entry = lines[line];
        const auto value = entry.simplified().split(' ').last();
        entry.replace(entry.lastIndexOf(value), value.size(), QByteArray::number(setting));
    }
    return lines.join('\n');
}

bool canStopSwap(qint64 available, qint64 used)
{
    // Keep a RAM margin even if another swap area appears to have room.
    return used >= 0 && available >= used && available - used >= (512LL << 20);
}

Setup swapSetup(const Snapshot &s)
{
    const auto &e = s.evidence;
    Setup result;
    result.fstab = e.fstabBytes;
    result.filesystem = e.rootFs;
    result.available = s.memory.value("MemAvailable", -1);
    result.compression = e.compression;
    result.zswap = e.zswap;
    const auto ram = s.memory.value("MemTotal", -1);
    const auto gib = ram > 0 ? 1 + (ram - 1) / GiB : 0;
    const auto reserve = qMax(2 * GiB, e.freeBytes / 10);
    if (e.freeBytes > reserve)
        result.limit = qMin<qint64>(65536, (e.freeBytes - reserve) / GiB);
    QString block;
    if (!s.activityKnown || !s.swapIssues.isEmpty() || !s.storageIssues.isEmpty() || ram <= 0)
        block = i18n("Incomplete swap or disk information. Check the inventory before making changes.");
    for (const auto &[source, reading] : {std::pair{"/etc/default/grub (.d)", &e.grub},
                                         std::pair{"initramfs-tools", &e.initResume},
                                         std::pair{"/etc/kernel/cmdline", &e.kernelCmdline},
                                         std::pair{"/proc/cmdline", &e.commandLine}}) {
        if (!reading->error.isEmpty()) {
            block = QString::fromLatin1(source) + " — " + reading->error;
            break;
        }
    }
    const auto bootText = e.commandLine.text + "\n" + e.grub.text + "\n" + e.initResume.text + "\n" + e.kernelCmdline.text;
    QString grubIssue;
    const auto managed = e.sleepGrub == Sleep::bootConfig({}, {}, 0) ? e.sleepGrub : QString();
    const auto args = Sleep::startupArguments(e.commandLine.text)
        + Sleep::startupOverrides(e.grub.text, e.kernelCmdline.text, grubIssue, managed);
    const bool resume = e.sleepGrub.contains("resume=UUID=") || e.resume.text != "0:0" || !e.resume.error.isEmpty()
        || !e.commandLine.error.isEmpty() || !e.grub.error.isEmpty() || !grubIssue.isEmpty()
        || !e.initResume.error.isEmpty() || !e.kernelCmdline.error.isEmpty()
        || std::ranges::any_of(args, [](const QString &arg) { return arg.startsWith("resume=") && arg != "resume=none"; })
        || e.initResume.text.contains(QRegularExpression(R"((?:^|\n)(?![ \t]*#)[^\n]*\bRESUME\s*=\s*(?!none\b))"));
    QByteArray context = result.fstab + '\0' + e.rootIdentity.toUtf8() + '\0' + bootText.toUtf8()
        + '\0' + e.resume.text.toUtf8() + '\0' + e.offset.text.toUtf8() + '\0' + QByteArray::number(e.compression);
    for (const auto &unit : e.units)
        context += '\0' + unit.path.toUtf8() + '\0' + unit.contents.text.toUtf8();
    context += '\0' + e.wantedUnits.join('\n').toUtf8();
    bool zram = false, configuredZram = e.zramManaged;
    int active = 0, disks = 0;
    for (const auto &a : s.swaps) {
        configuredZram |= a.zram && !a.configuration.isEmpty();
        // Count each disk area once, even if its physical offset requires administrator access.
        if (a.activeOrStartupDisk())
            ++disks;
        if (a.active) {
            zram |= a.zram;
            ++active;
            context += '\0' + a.path.toUtf8() + '\0' + a.priority.toUtf8();
        }
    }
    QVariantList choices, methods;
    auto sleep = Sleep::settings(s);
    const bool automatic = sleep.value("automatic").toBool();
    // Failure to confirm the session's permission does not disable the system policy.
    const bool protectAuto = sleep.value("unknown").toBool()
        ? e.automaticResume || (e.resume.text == "0:0" && !e.sleepPolicy.isNull())
        : sleep.take("protectAuto").toBool();
    if (!automatic && !sleep["uuid"].toString().isEmpty()) {
        const auto *device = s.resolve("UUID=" + sleep["uuid"].toString());
        if (!device || device->number != e.resume.text || sleep["offset"].toString() != e.offset.text
            || !e.resume.error.isEmpty() || !e.offset.error.isEmpty())
            sleep["pending"] = true;
    }
    context += '\0' + e.systemSleep.text.toUtf8() + '\0' + e.sleepPolicy.toUtf8() + '\0' + e.sleepInit.toUtf8() + '\0' + QByteArray::number(gib);
    context += char(automatic);
    sleep["stamp"] = QString::fromLatin1(QCryptographicHash::hash(context, QCryptographicHash::Sha256).toHex());
    auto add = [&](Target t, const QString &id, const QString &label) {
        const auto binding = QByteArray::number(t.line) + ':' + QByteArray::number(t.boot) + ':'
            + QByteArray::number(t.bootPriority) + ':' + QByteArray::number(configuredZram);
        const auto material = context + '\0' + t.path.toUtf8() + '\0' + id.toUtf8() + '\0' + binding + '\0' + t.uuid.toUtf8();
        t.stamp = QString::fromLatin1(QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex());
        t.protectedResume = (resume && !t.create) || (protectAuto && disks > 0);
        const QVariantMap choice{{"label", label}, {"path", t.path}, {"stamp", t.stamp}, {"create", t.create}, {"file", t.number.isEmpty()},
                                 {"invalidPriority", t.invalidPriority}, {"size", t.size}, {"repairable", t.repairable}, {"eligible", t.eligible}, {"uuid", t.uuid},
                                 {"active", t.active}, {"boot", t.boot}, {"configured", t.line >= 0}, {"priority", t.priority},
                                 {"bootPriority", t.bootPriority}, {"guarded", t.protectedResume}, {"headroom", canStopSwap(result.available, t.used)}};
        result.targets << t;
        choices << choice;
    };
    auto method = [&](const QString &name, std::optional<bool> available, const QString &detail) {
        methods << QVariantMap{{"name", name}, {"available", available ? QVariant(*available) : QVariant()}, {"detail", detail}};
    };
    int partitions = 0, volumes = 0, files = 0;
    bool fileDenied = false;
    QStringList excluded;
    const auto *backing = e.newBacking.isEmpty() ? nullptr : s.resolve(e.newBacking);
    const auto persistentDisk = [&](const Swap &a) {
        return a.device && !a.device->uuid.isEmpty() && s.resolve("UUID=" + a.device->uuid) == a.device
            && QRegularExpression("^[a-zA-Z0-9-]+$").match(a.device->uuid).hasMatch() && !s.volatileSwap(a);
    };
    const auto earlyUnlock = [](const Device &d) {
        return !d.encrypted || (d.allKeysPersistent && d.mounts.contains("/"));
    };
    auto areas = s.swaps;
    for (const auto &d : s.devices) {
        if (d.fs == "swap" && (d.type == "part" || d.type == "lvm") && !areas.contains(d.path)) {
            auto &area = areas[d.path];
            area.path = d.path;
            area.device = &d;
        }
    }
    for (const auto &a : areas) {
        if (a.zram || s.loopBacked(a.device, a.backing.isEmpty() ? a.path : a.backing))
            continue;
        Target t;
        t.path = t.spec = a.path;
        t.active = a.active;
        t.used = a.used;
        QString id;
        if (readBoot(t, a, result.fstab)) {
            if (a.file) {
                id = fileIdentity(a.path, fileDenied);
                files += !id.isEmpty();
            } else if (a.device) {
                const auto &d = *a.device;
                t.spec = "UUID=" + d.uuid;
                const bool ambiguous = std::ranges::any_of(s.swaps, [&](const Swap &other) {
                    return !other.device && !other.file && d.matches(other.path);
                });
                if (!ambiguous && d.fs == "swap" && (d.type == "part" || d.type == "lvm") && !d.ephemeral
                    && QRegularExpression("^[a-zA-Z0-9-]+$").match(d.uuid).hasMatch()
                    && s.resolve(t.spec) == &d && (d.mounts.isEmpty() || d.mounts == QStringList{"[SWAP]"})) {
                    t.number = d.number;
                    id = t.spec + ":" + d.number + ":" + QString::number(d.bytes);
                    d.type == "part" ? ++partitions : ++volumes;
                }
            }
        }
        if (id.isEmpty()) {
            excluded << a.path;
            continue;
        }
        const bool disk = persistentDisk(a);
        const bool resumable = disk && earlyUnlock(*a.device);
        if (resumable)
            t.uuid = a.device->uuid;
        const bool supportedFile = a.filesystem == "ext4" || a.filesystem == "xfs" || a.filesystem == "btrfs";
        t.eligible = !t.invalidPriority && resumable && a.active && t.boot && a.size >= ram && (!a.file || supportedFile);
        if (!t.invalidPriority && a.file && supportedFile && a.active && a.path == e.newPath && a.filesystem == e.rootFs
            && disk && a.device == backing
            && a.size > 0 && a.size < (65536LL << 30) && QFileInfo(a.path).size() == ((a.size / GiB + 1) * GiB)) {
            t.size = int(a.size / GiB + 1);
            t.repairable = resumable && !sleep["policyOnly"].toBool() && t.boot && sleep["enabled"].toBool() && sleep["path"] == t.path && sleep["uuid"] == t.uuid
                && (!sleep["minutes"].toInt() || sleep["suspend"].toBool())
                && sleep["supported"].toBool() && sleep["modeAvailable"].toBool() && sleep["error"].toString().isEmpty();
        }
        t.priority = a.active ? qMax(-1, a.priority.toInt()) : t.bootPriority;
        add(t, id, a.path + (t.active ? i18n(" (active)") : i18n(" (inactive)")));
    }
    QString fileIssue = e.fileIssue;
    if (fileIssue.isEmpty() && (s.loopBacked(backing, e.newBacking) || (!backing && s.loopBacked(nullptr, e.newPath))))
        fileIssue = i18n("The swap location is on a disk image.");
    if (areas.contains(e.newPath))
        fileIssue = i18n("The reserved location already has a configuration.");
    const bool unknownSpace = fileIssue.isEmpty() && e.freeBytes < 0;
    if (fileIssue.isEmpty() && result.limit < 1)
        fileIssue = e.freeBytes < 0 ? i18n("Free space is unknown.") : i18n("No space left after the safety reserve.");
    if (fileIssue.isEmpty() && !e.newPath.isEmpty()) {
        Target t;
        t.path = t.spec = e.newPath;
        t.create = true;
        Swap proposed;
        proposed.device = backing;
        if (persistentDisk(proposed) && earlyUnlock(*backing))
            t.uuid = backing->uuid;
        add(t, e.rootIdentity, i18n("New swap file on %1", e.rootFs));
        method(i18n("New swap file"), true, i18n("Up to %1 GiB on %2 after keeping at least 2 GiB or 10% of free space.", result.limit, e.rootFs));
    } else
        method(i18n("New swap file"), unknownSpace || fileIssue.isEmpty() ? std::nullopt : std::optional(false),
               fileIssue.isEmpty() ? i18n("Unknown") : fileIssue);
    auto existing = [&](const QString &name, int count) {
        if (!count && (!s.activityKnown || !s.swapIssues.isEmpty() || !s.storageIssues.isEmpty()))
            method(name, {}, i18n("Incomplete swap or disk information. Check the inventory before making changes."));
        else
            method(name, count > 0, count ? i18n("%1 available", count) : i18n("No suitable area found."));
    };
    if (!files && fileDenied)
        method(i18n("Existing swap files"), {}, i18n("Permission denied") + ". " + i18n("Choose Check as Administrator to verify the swap file location."));
    else
        existing(i18n("Existing swap files"), files);
    existing(i18n("Existing swap partitions"), partitions);
    const auto space = partitionSpace(e);
    method(i18n("New partition"), space, !space ? i18n("Unknown. Check unallocated space in a partition editor.")
        : *space ? i18n("Space detected. Create a partition in a partition editor, then refresh.")
                 : i18n("Unavailable. No unallocated space of at least 1 GiB on the detected GPT disks."));
    existing(i18n("Logical volumes (LVM)"), volumes);
    method(i18n("Compressed memory (zram)"), zram || e.zramSupport ? std::optional(true) : std::nullopt,
        zram ? i18n("Active. Keep the current manager. RAM cannot store a hibernation image.")
        : configuredZram ? i18n("Configured but inactive. Check the zram manager before adding disk swap.")
        : e.zramSupport ? i18n("Kernel module loaded. Configure with your distribution’s zram manager.")
                        : i18n("No loaded zram module detected. Support is unknown."));
    const auto kernel = e.zswapOption();
    const auto &rule = result.zswap;
    const auto cacheDetail = e.compression < 0 ? (e.compressionError.isEmpty() ? i18n("Unknown") : e.compressionError)
        : e.compression ? i18n("Enabled. Compresses pages before writing to swap.") : i18n("Available. Recommended with disk swap.");
    const bool missing = e.compressionError == i18n("Unavailable");
    method(i18n("Disk cache (zswap)"), missing || e.compression >= 0 ? std::optional(!missing) : std::nullopt,
           cacheDetail + (kernel.isEmpty() ? QString() : "\n" + i18n("Kernel option at this boot: %1", kernel)));
    if (!excluded.isEmpty())
        method(i18n("Other swap"), {}, i18n("Managed elsewhere or status unknown") + "\n" + excluded.join(", "));
    int selected = 0;
    for (int i = 0; i < result.targets.size(); ++i) {
        if (result.targets[i].boot && !result.targets[selected].boot)
            selected = i;
        if (result.targets[i].active) {
            selected = i;
            break;
        }
    }
    result.view = {{"hibernation", sleep}, {"choices", choices}, {"methods", methods}, {"selected", selected}, {"active", active},
                   {"zswap", QVariantMap{{"boot", rule.value}, {"stamp", rule.stamp}, {"error", rule.error}}},
                   {"zram", zram || configuredZram}, {"compression", e.compression}, {"block", block}, {"limit", result.limit}, {"protectAuto", protectAuto ? disks : 0},
                   {"ram", gib}, {"normal", qBound(2LL, (gib + 3) / 4, 8LL)}, {"sleep", gib + 1}};
    return result;
}

QByteArray startupTable(const Setup &setup, const Target &target, bool boot, int priority)
{
    if (!target.invalidPriority && boot == target.boot && (!boot || priority == target.bootPriority))
        return setup.fstab;
    const auto pri = priority < 0 ? QByteArray() : ",pri=" + QByteArray::number(priority);
    if (target.line < 0) {
        auto bytes = setup.fstab;
        if (!bytes.isEmpty() && !bytes.endsWith('\n'))
            bytes += '\n';
        return bytes + target.spec.toUtf8() + " none swap defaults,nofail" + pri + " 0 0\n";
    }
    auto lines = setup.fstab.split('\n');
    auto &line = lines[target.line];
    static const QRegularExpression options(R"(^\s*\S+\s+\S+\s+swap\s+(\S+))");
    auto text = QString::fromUtf8(line);
    const auto match = options.match(text);
    auto opts = match.captured(1).split(',');
    const bool updatePriority = boot || target.invalidPriority;
    opts.removeIf([updatePriority](const QString &o) {
        return o == "auto" || o == "noauto" || (updatePriority && o.startsWith("pri="));
    });
    if (!boot)
        opts << "noauto";
    if (opts.isEmpty())
        opts << "defaults";
    text.replace(match.capturedStart(1), match.capturedLength(1), opts.join(',') + (updatePriority ? QString::fromLatin1(pri) : QString()));
    line = text.toUtf8();
    return lines.join('\n');
}
