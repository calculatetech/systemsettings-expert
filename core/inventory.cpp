// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "snapshot.h"
#include <KLocalizedString>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QtConcurrentRun>
#include <algorithm>
#include <cerrno>
#include <sys/stat.h>

namespace {
QStringList fields(QString text)
{
    text.replace('\t', ' ').replace('\r', ' ');
    if (text.startsWith('#'))
        return {};
    return text.section(" #", 0, 0).split(' ', Qt::SkipEmptyParts);
}

// systemd reads fstab with getmntent. Debian cryptroot uses printf %b.
const QRegularExpression quotedTag(R"(^((?:PART)?(?:UUID|LABEL)=)(["'])(.*)\2$)");
const QRegularExpression mountEscape(R"(\\(040|011|012|134|\\))");
const QRegularExpression crypttabEscape(R"(\\(0?[0-7]{1,3}|\\))");

QString decode(const QString &path, const QRegularExpression &escape)
{
    // Never decode a resulting backslash twice.
    auto matches = escape.globalMatch(path);
    if (!matches.hasNext())
        return path;
    QByteArray bytes;
    qsizetype start = 0;
    while (matches.hasNext()) {
        const auto match = matches.next();
        bytes += QStringView(path).sliced(start, match.capturedStart() - start).toUtf8();
        const auto code = match.capturedView(1);
        bytes += code == "\\" ? '\\' : char(code.toInt(nullptr, 8));
        start = match.capturedEnd();
    }
    bytes += QStringView(path).sliced(start).toUtf8();
    return bytes.isValidUtf8() && !bytes.contains('\0') ? QString::fromUtf8(bytes) : QString();
}

QString devicePath(const QString &spec)
{
    if (spec.startsWith('/') && QFileInfo(spec).isSymLink())
        return QFileInfo(spec).canonicalFilePath();
    return spec;
}

bool isSwapFilePath(const QString &path)
{
    return path.startsWith('/') && (!path.startsWith("/dev/") || QFileInfo(path).isFile());
}

QString diskAlias(const QString &key, const QString &value)
{
    // udev uses blkid_encode_string. Preserve UTF-8 and escape unsafe ASCII bytes.
    QString encoded = "/dev/disk/by-" + key.toLower() + '/';
    for (const auto c : value) {
        if (c.unicode() >= 128 || c.isLetterOrNumber() || QStringLiteral("#+-.:=@_").contains(c))
            encoded += c;
        else
            encoded += QStringLiteral("\\x%1").arg(int(c.unicode()), 2, 16, QChar('0'));
    }
    return encoded;
}

qint64 kib(const QString &text)
{
    bool ok;
    const qint64 value = text.toLongLong(&ok);
    return ok && value >= 0 && value <= INT64_MAX / 1024 ? value * 1024 : -1;
}

void addDevices(Snapshot &s, const QJsonArray &array)
{
    for (auto item : array) {
        const auto record = item.toObject();
        const QString path = record["name"].toString();
        const QString number = record["maj:min"].toString();
        if (!path.startsWith("/dev/") || number.isEmpty()) {
            s.storageIssues << i18n("Incomplete block device information from lsblk.");
            continue;
        }
        auto &d = s.devices[number];
        d.path = path;
        d.number = number;
        d.kernel = record["kname"].toString();
        d.type = record["type"].toString().trimmed();
        const auto filesystem = record["fstype"];
        d.fs = filesystem.toString();
        if (d.type.isEmpty() || (!filesystem.isString() && !filesystem.isNull()))
            s.storageIssues << i18n("Incomplete block device information from lsblk.");
        d.uuid = record["uuid"].toString();
        d.partUuid = record["partuuid"].toString();
        d.label = record["label"].toString();
        d.partLabel = record["partlabel"].toString();
        d.bytes = record["size"].toInteger(-1);
        for (auto mount : record["mountpoints"].toArray()) {
            if (mount.isString() && !d.mounts.contains(mount.toString()))
                d.mounts << mount.toString();
        }
        addDevices(s, record["children"].toArray());
    }
}

void linkDevices(Snapshot &s, const QJsonArray &array, const QMap<QString, QStringList> &keys,
                 const Device *parent = nullptr)
{
    for (auto item : array) {
        const auto record = item.toObject();
        auto device = s.devices.find(record["maj:min"].toString());
        if (device == s.devices.end() || device->path != record["name"].toString())
            continue;
        auto &d = *device;
        if (parent) {
            const bool first = d.parents.isEmpty();
            if (!d.parents.contains(parent->path))
                d.parents << parent->path;
            // A logical volume can span encrypted and plaintext devices.
            d.encrypted = (first || d.encrypted) && parent->encrypted;
            if (parent->ephemeral)
                d.ephemeral = parent->ephemeral;
            d.allKeysPersistent &= parent->allKeysPersistent;
        }
        if (d.type == "crypt") {
            d.encrypted = true;
            const auto entry = keys.value(d.path.section('/', -1));
            const auto source = entry.value(1);
            // systemd can use the literal spelling instead.
            const auto decoded = decode(source, crypttabEscape);
            const auto *backing = s.resolve(source);
            const auto *unescaped = decoded == source ? backing : s.resolve(decoded);
            const bool ambiguous = parent && !source.isEmpty() && ((!backing && parent->matches(source))
                || (!unescaped && parent->matches(decoded)) || (backing && unescaped && backing != unescaped));
            if (ambiguous)
                s.storageIssues << i18n("Multiple devices match the crypttab source for %1.", d.path);
            const QString key = parent && !ambiguous && (backing == parent || unescaped == parent) ? entry.value(2) : QString();
            const auto decodedKey = decode(key, crypttabEscape);
            const auto randomKey = [](const QString &path) {
                static const QStringList devices{"/dev/random", "/dev/urandom", "/dev/hw_random", "/dev/hwrng"};
                return devices.contains(path) || (path.startsWith('/') && devices.contains(QFileInfo(path).canonicalFilePath()));
            };
            const auto options = entry.value(3).split(',');
            // A keyscript receives the third field as its argument.
            const bool scripted = std::ranges::any_of(options, [](const QString &option) { return option.section('=', 0, 0) == "keyscript"; });
            if (!scripted && ((backing == parent && randomKey(key)) || (unescaped == parent && randomKey(decodedKey))))
                d.ephemeral = i18n("Encrypted with a new random key at each boot");
            else if (!key.isEmpty() && !d.ephemeral) {
                for (const auto &option : options) {
                    const auto name = option.section('=', 0, 0);
                    if (name == "tmp" || name == "swap") {
                        d.ephemeral = i18n("The %1 option in crypttab can reformat this encrypted device at startup.", name);
                        break;
                    }
                }
            }
            const bool uncertainKey = scripted || (backing == parent && unescaped == parent && key != decodedKey);
            d.allKeysPersistent &= parent && parent->fs == "crypto_LUKS" && !key.isEmpty() && !uncertainKey && !d.ephemeral;
        }
        linkDevices(s, record["children"].toArray(), keys, &d);
    }
}

void blockDevices(Snapshot &s)
{
    QMap<QString, QStringList> keys;
    for (const auto &line : s.evidence.crypttab.text.split('\n')) {
        const auto f = fields(line);
        if (f.size() < 2)
            continue;
        if (keys.contains(f[0])) {
            s.storageIssues << i18n("Multiple entries in /etc/crypttab define the same mapping. Check for duplicates.");
            keys[f[0]].clear();
        } else {
            keys.insert(f[0], f.mid(0, 4));
        }
    }
    auto records = QJsonDocument::fromJson(s.evidence.blocks.text.toUtf8()).object().value("blockdevices");
    if (!s.evidence.blocks.error.isEmpty())
        s.storageIssues << s.evidence.blocks.error;
    else if (!records.isArray())
        s.storageIssues << i18n("Cannot interpret the block device list from lsblk.");
    else {
        // A later partition can make a crypttab identifier ambiguous.
        addDevices(s, records.toArray());
        linkDevices(s, records.toArray(), keys);
    }
    if (!s.evidence.crypttab.error.isEmpty())
        s.storageIssues << "/etc/crypttab — " + s.evidence.crypttab.error;
}

void mapSwap(Swap &swap, const Mapping &map, const Snapshot &s)
{
    swap.filesystem = map.filesystem;
    swap.backing = map.device;
    swap.device = s.resolve(map.device);
    if (!map.position.error.isEmpty()) {
        swap.mapError = map.position.error;
        return;
    }
    bool ok;
    quint64 offset = map.position.text.toULongLong(&ok);
    if (!ok || map.position.text.startsWith('-') || offset == 0)
        swap.mapError = i18n("Unknown physical offset");
    else if (map.filesystem == "btrfs")
        swap.pages = offset;
    else if ((map.filesystem == "ext4" || map.filesystem == "xfs") && map.pageSize > 0 && offset % map.pageSize == 0)
        swap.pages = offset / map.pageSize;
    else
        swap.mapError = i18n("Cannot verify a page-aligned offset");
}

void activeSwap(Snapshot &s, const Probe *source)
{
    const auto &e = s.evidence;
    for (const auto &line : e.memory.text.split('\n')) {
        const auto f = fields(line);
        if (f.size() == 3 && f[2] == "kB")
            s.memory.insert(f[0].chopped(1), kib(f[1]));
    }
    if (!e.swaps.error.isEmpty())
        s.swapIssues << "/proc/swaps — " + e.swaps.error;
    if (e.swaps.text.section('\n', 0, 0).simplified() != "Filename Type Size Used Priority") {
        if (e.swaps.error.isEmpty())
            s.swapIssues << "/proc/swaps — " + i18n("Unknown format");
        return;
    }
    s.activityKnown = e.swaps.error.isEmpty();
    for (auto line : e.swaps.text.split('\n').mid(1)) {
        const auto f = line.replace('\t', ' ').split(' ', Qt::SkipEmptyParts);
        if (f.isEmpty())
            continue;
        bool priorityValid = false;
        if (f.size() == 5)
            f[4].toInt(&priorityValid);
        if (!priorityValid || !f[0].startsWith('/') || (f[1] != "file" && f[1] != "partition")
            || kib(f[2]) < 0 || kib(f[3]) < 0 || kib(f[3]) > kib(f[2])) {
            s.activityKnown = false;
            s.swapIssues << i18n("Incomplete swap record in /proc/swaps.");
            continue;
        }
        auto &a = s.area(decode(f[0], mountEscape));
        a.active = true;
        a.file = f[1] == "file";
        a.size = kib(f[2]);
        a.used = kib(f[3]);
        a.priority = f[4];
        if (!source)
            continue;
        if (a.file)
            mapSwap(a, source->mapFile(a.path), s);
        else
            a.pages = 0;
    }
}

QString priority(const QStringList &options, QString fallback = {})
{
    // swapon reads the first pri option, even when systemd appends a fallback.
    for (const auto &option : options) {
        if (option == "pri" || option == "pri=")
            return i18n("Invalid");
        if (option.startsWith("pri=")) {
            fallback = option.mid(4);
            break;
        }
    }
    if (fallback.isEmpty())
        return {};
    bool valid;
    const int value = fallback.toInt(&valid);
    if (valid && value == -1)
        return i18n("automatic");
    return valid && value >= 0 && value <= 32767 ? QString::number(value) : i18n("Invalid");
}

QString swapUnitPath(const QString &name)
{
    const auto stem = name.chopped(5).toUtf8();
    if (stem == "-")
        return "/";
    // Slashes become dashes. Literal dashes and other escaped bytes use \xHH.
    const auto bytes = QByteArray::fromPercentEncoding(QByteArray(stem).replace('-', '/').replace("\\x", "%"));
    if (bytes.isEmpty() || bytes.contains('\0') || !bytes.isValidUtf8())
        return {};
    // systemd checks that escaping the path again produces the exact unit name.
    QByteArray encoded;
    for (const char c : bytes) {
        if (c == '/')
            encoded += '-';
        else if (QByteArrayView("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:_").contains(c)
                 || (c == '.' && !encoded.isEmpty()))
            encoded += c;
        else
            encoded += "\\x" + QByteArray(1, c).toHex();
    }
    const auto path = QString::fromUtf8('/' + bytes);
    return encoded == stem && path == QDir::cleanPath(path) ? path : QString();
}

QString swapDevicePath(const QString &spec)
{
    // systemd converts fstab and What= tags to udev paths before naming the unit.
    static const QRegularExpression tag(R"(^((?:PART)?(?:UUID|LABEL))=(.*)$)");
    const auto match = tag.match(spec);
    return match.hasMatch() ? diskAlias(match.captured(1), match.captured(2)) : spec;
}

void configuredSwap(Snapshot &s)
{
    const auto &e = s.evidence;
    auto configuredArea = [&](const QString &spec) -> Swap & {
        if (!s.swaps.contains(spec) && isSwapFilePath(spec)) {
            const auto path = QFile::encodeName(spec);
            QString failure;
            for (auto &area : s.swaps) {
                if (!area.file)
                    continue;
                // Some libstdc++ builds discard EACCES in filesystem::equivalent.
                const auto other = QFile::encodeName(area.path);
                struct stat entry, known;
                if (::stat(path.constData(), &entry) || ::stat(other.constData(), &known)) {
                    if (errno != ENOENT)
                        failure = errno == EACCES || errno == EPERM ? i18n("Permission denied") : i18n("Cannot read this source");
                } else if (entry.st_dev == known.st_dev && entry.st_ino == known.st_ino) {
                    return area;
                }
            }
            if (!failure.isEmpty()) {
                auto &area = s.area(spec);
                area.mapError = failure;
                s.swapIssues << (s.loopBacked(area.device, spec) ? i18n("Other swap") : spec) + " — " + failure;
                return area;
            }
        }
        return s.area(spec);
    };
    if (!e.fstab.error.isEmpty())
        s.swapIssues << "/etc/fstab — " + e.fstab.error;
    const auto lines = (e.fstabBytes.isNull() ? e.fstab.text : QString::fromUtf8(e.fstabBytes)).split('\n');
    auto wanted = e.wantedUnits;
    // Read the persistent requests even before systemd regenerates the mount units.
    for (const auto &line : lines) {
        if (!line.contains("x-systemd."))
            continue;
        const auto mount = fields(line);
        if (!mount.value(1).startsWith('/') || mount.value(2) == "swap" || mount.value(2) == "autofs")
            continue;
        static const QRegularExpression separator(R"((?<!\\),)");
        for (const auto &option : decode(mount.value(3), mountEscape).split(separator)) {
            if (!option.endsWith(".swap") || option.contains('/'))
                continue;
            if (!option.startsWith("x-systemd.requires=") && !option.startsWith("x-systemd.wants=") && !option.startsWith("x-systemd.onfailure="))
                continue;
            QByteArray unit;
            for (char c : option.section('=', 1).replace("\\,", ",").toUtf8()) {
                if (QByteArrayView("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:_.-\\@").contains(c))
                    unit += c;
                else
                    unit += "\\x" + QByteArray(1, c).toHex();
            }
            wanted << QString::fromLatin1(unit);
        }
    }
    wanted.removeDuplicates();
    // A template can pull in any configured area (e.g. Wants=%i.swap).
    const bool dynamicRequest = std::ranges::any_of(e.wantedUnits, [](const QString &name) { return name.contains('%'); });
    // Match pending requests without inventing a generated unit or listing it twice.
    auto pendingPaths = wanted;
    for (const auto &unit : e.units) {
        if (!unit.path.startsWith("/run/") || unit.path.startsWith("/run/systemd/generator/"))
            pendingPaths.removeOne(unit.path.section('/', -1));
    }
    for (auto &name : pendingPaths)
        name = swapUnitPath(name);
    int index = -1;
    for (const auto &line : lines) {
        ++index;
        const auto f = swapFields(line);
        if (f.isEmpty())
            continue;
        auto spec = f[0];
        spec = decode(spec.replace(quotedTag, "\\1\\3"), mountEscape);
        if (spec.isEmpty() || spec.contains(QChar::Null)) {
            s.swapIssues << "/etc/fstab — " + i18n("Unknown format");
            continue;
        }
        // Keep .. intact because a preceding path component may be a symlink.
        if (spec.startsWith('/')) {
            static const QRegularExpression redundantSeparators(R"(/(?:\.?/)+)");
            spec.replace(redundantSeparators, "/");
        }
        auto &a = configuredArea(spec);
        const auto options = f.value(3).split(',');
        const bool manual = options.lastIndexOf("noauto") > options.lastIndexOf("auto");
        const bool requested = !pendingPaths.isEmpty() && pendingPaths.contains(swapDevicePath(spec));
        a.atBoot |= !manual || requested || dynamicRequest;
        a.managed |= requested || dynamicRequest;
        const QString boot = manual ? i18n("manual (noauto)") : i18n("at startup");
        QString entry = i18n("fstab, %1", boot);
        if (requested)
            entry += i18n(" (requested by another unit)");
        else if (manual && dynamicRequest)
            entry += i18n(" (startup unknown)");
        if (const auto pri = priority(options); !pri.isEmpty())
            entry += i18n(", priority %1", pri);
        a.bootLines << index;
        a.configuration << entry;
    }
    s.swapIssues << e.unitErrors;
    for (const auto &unit : e.units) {
        if (!unit.contents.error.isEmpty()) {
            s.swapIssues << unit.path + " — " + unit.contents.error;
            continue;
        }
        QMap<QString, QString> values;
        bool inSwap = false;
        QString pending;
        // systemd joins lines ending in an unescaped backslash, skipping intervening comments.
        for (auto part : (unit.contents.text + '\n').split('\n')) {
            if (part.endsWith('\r'))
                part.chop(1);
            if (part.trimmed().startsWith('#') || part.trimmed().startsWith(';'))
                continue;
            pending += part;
            auto end = part.size();
            while (end > 0 && part.at(end - 1) == '\\')
                --end;
            if ((part.size() - end) % 2) {
                pending.back() = ' ';
                continue;
            }
            const auto line = pending.trimmed();
            pending.clear();
            if (line.startsWith('['))
                inSwap = line == "[Swap]";
            if (inSwap && line.contains('='))
                values.insert(line.section('=', 0, 0).trimmed(), line.section('=', 1).trimmed());
        }
        QString owner = unit.path.section('/', -1);
        const auto path = swapUnitPath(owner);
        auto what = values.value("What");
        // A pair of percent signs denotes one literal percent in a unit file.
        static const QRegularExpression specifier("(?:^|[^%])(?:%%)*%[a-zA-Z0-9]");
        const bool dynamic = what.contains(specifier);
        what.replace("%%", "%").replace(quotedTag, "\\1\\3");
        what = swapDevicePath(what);
        if (path.isEmpty() || unit.contents.text.isEmpty() || dynamic || what.split('/').contains("..")
            || (!what.isEmpty() && QDir::cleanPath(what) != path)) {
            s.swapIssues << i18n("Cannot identify the swap area in %1.", unit.path);
            continue;
        }
        auto &a = configuredArea(path);
        const bool generated = unit.path.startsWith("/run/systemd/generator/");
        const bool temporary = unit.path.startsWith("/run/") && !generated;
        // A persistent target can explicitly pull in an fstab unit even with noauto.
        const bool requested = !temporary && wanted.contains(owner);
        a.atBoot |= requested || (!temporary && dynamicRequest);
        if (s.loopBacked(a.device, a.path))
            owner = i18n("systemd swap unit");
        if (generated)
            owner += i18n(" (generated)");
        if (temporary)
            owner += i18n(" (temporary)");
        else if (requested)
            owner += i18n(" (requested by another unit)");
        else if (!generated)
            owner += i18n(" (startup unknown)");
        const auto pri = priority(values.value("Options").split(','), values.value("Priority"));
        if (!pri.isEmpty())
            owner += i18n(", priority %1", pri);
        if (!generated || requested || a.bootLines.isEmpty())
            a.managed = true;
        a.configuration << owner;
    }
    for (auto &a : s.swaps)
        a.configuration.removeDuplicates();
}

}

QStringList swapFields(const QString &line)
{
    const auto f = fields(line);
    return f.value(2) == "swap" ? f : QStringList();
}

bool enoughMemoryToStop(const QString &path, const Evidence &activity)
{
    Snapshot current;
    current.evidence = activity;
    activeSwap(current, nullptr);
    if (!current.activityKnown || !activity.memory.error.isEmpty())
        return false;
    const auto available = current.memory.value("MemAvailable", -1);
    for (const auto &area : current.swaps) {
        if (area.path == path || (path.startsWith("/dev/") && devicePath(area.path) == devicePath(path)))
            return canStopSwap(available, area.used);
    }
    return false;
}

void scan(Snapshot &s, const Probe &source)
{
    s.evidence = source.collect();
    blockDevices(s);
    activeSwap(s, &source);
    configuredSwap(s);
}

QString Device::id() const
{
    if (!uuid.isEmpty())
        return "UUID=" + uuid;
    if (!partUuid.isEmpty())
        return "PARTUUID=" + partUuid;
    return i18n("No stable identifier reported");
}

bool Device::matches(const QString &spec) const
{
    if (spec.isEmpty())
        return false;
    auto tag = [&](const QString &key, const QString &value) {
        return !value.isEmpty() && (spec == key + '=' + value
            || (spec.startsWith("/dev/disk/by-") && spec == diskAlias(key, value)));
    };
    return spec == path || spec == kernel || spec == number
        || tag("UUID", uuid) || tag("PARTUUID", partUuid) || tag("PARTLABEL", partLabel) || tag("LABEL", label);
}

std::optional<bool> Snapshot::suppliesBoot(const Device &device) const
{
    if (!evidence.fstab.error.isEmpty() || !storageIssues.isEmpty())
        return std::nullopt;
    QMap<QString, const Device *> mounts;
    for (const auto &d : devices) {
        for (const auto &path : d.mounts) {
            if (path != "/" && path != "/boot" && path != "/boot/grub")
                continue;
            if (mounts.contains(path) && mounts[path] != &d)
                return std::nullopt;
            mounts.insert(path, &d);
        }
    }
    for (const auto &line : evidence.fstab.text.split('\n')) {
        const auto entry = fields(line);
        const auto mount = QDir::cleanPath(decode(entry.value(1), mountEscape));
        if (mount != "/boot" && mount != "/boot/grub" && (mount != "/" || mounts.contains("/boot")))
            continue;
        if (!mounts.contains(mount) || resolve(decode(entry.value(0).replace(quotedTag, "\\1\\3"), mountEscape)) != mounts[mount])
            return std::nullopt;
    }
    QStringList paths{mounts.contains("/boot") ? "/boot" : "/"};
    if (mounts.contains("/boot/grub"))
        paths << "/boot/grub";
    QList<const Device *> pending;
    for (const auto &path : paths) {
        const auto *source = mounts.value(path);
        // lsblk can show the mount on just one member of a Btrfs filesystem.
        if (!source || (source->fs == "btrfs" && !btrfsIssue(path).isEmpty()))
            return std::nullopt;
        pending << source;
    }
    QSet<const Device *> visited;
    while (!pending.isEmpty()) {
        auto *d = pending.takeLast();
        if (!d || (d->parents.isEmpty() && d->type != "disk" && d->type != "part"))
            return std::nullopt;
        if (visited.contains(d))
            continue;
        visited.insert(d);
        for (const auto &parent : d->parents)
            pending << resolve(parent);
    }
    return visited.contains(&device);
}

bool Snapshot::fixedSlot(const Device &device) const
{
    if (!evidence.grub.error.isEmpty() || !evidence.kernelCmdline.error.isEmpty())
        return true;
    static const QRegularExpression pinned("key-?slot=");
    static const QRegularExpression literalId("^[A-Za-z0-9-]+$");
    const auto differentUuid = [&](const QString &spec) {
        const auto prefix = QStringLiteral("/dev/disk/by-uuid/");
        const auto id = spec.startsWith("UUID=") ? spec.mid(5)
            : spec.startsWith(prefix) ? spec.mid(prefix.size()) : QString();
        return literalId.match(id).hasMatch() && id.compare(device.uuid, Qt::CaseInsensitive) != 0;
    };
    for (const auto &line : evidence.crypttab.text.split('\n')) {
        const auto entry = fields(line);
        if (!entry.value(3).contains(pinned))
            continue;
        const auto spec = decode(entry.value(1), crypttabEscape);
        if (differentUuid(spec))
            continue;
        const auto *source = resolve(spec);
        if (!source || source == &device || resolve(entry.value(1)) == &device)
            return true;
    }
    QStringList arguments = evidence.commandLine.text.simplified().split(' ', Qt::SkipEmptyParts);
    for (const auto &line : evidence.kernelCmdline.text.split('\n'))
        if (!line.trimmed().startsWith('#'))
            arguments += line.simplified().split(' ', Qt::SkipEmptyParts);
    // Read literal assignments without evaluating shell code. Quoted fragments concatenate.
    QString setting;
    QChar quote;
    bool boundary = true;
    bool compound = false;
    for (const auto &line : evidence.grub.text.split('\n')) {
        bool continued = false;
        for (qsizetype i = 0; i < line.size(); ++i) {
            const QChar c = line.at(i);
            if (c == '\\' && quote != '\'') {
                if (++i == line.size()) {
                    continued = true;
                    break;
                }
                setting += line.at(i);
            } else if (!quote.isNull() && c == quote) {
                quote = {};
            } else if (quote.isNull() && (c == '\'' || c == '"')) {
                quote = c;
            } else if (quote.isNull() && c == '#' && boundary) {
                break;
            } else {
                if ((quote.isNull() && QStringLiteral(";|&<>").contains(c))
                    || (quote != '\'' && (c == '$' || c == '`')))
                    compound = true;
                setting += c;
                boundary = quote.isNull() && c.isSpace();
                continue;
            }
            boundary = false;
        }
        if (continued)
            continue;
        if (!quote.isNull()) {
            setting += '\n';
            continue;
        }
        if (setting.contains(pinned)) {
            static const QRegularExpression assignment(R"(^(?:export\s+)?GRUB_CMDLINE_LINUX(?:_DEFAULT)?=)");
            if (compound || !assignment.match(setting.trimmed()).hasMatch())
                return true;
            arguments += setting.section('=', 1).simplified().split(' ', Qt::SkipEmptyParts);
        }
        setting.clear();
        boundary = true;
        compound = false;
    }
    if (setting.contains(pinned))
        return true;
    for (const auto &arg : arguments) {
        const auto options = arg.section('=', 1);
        if (!arg.contains(pinned))
            continue;
        if (arg.startsWith("cryptopts=")) {
            const auto sources = options.split(',').filter(QRegularExpression("^source="));
            if (sources.size() == 1 && differentUuid(sources.first().mid(7)))
                continue;
        }
        if (!options.contains(QRegularExpression("^[a-fA-F0-9-]{36}=")) || options.startsWith(device.uuid + '=', Qt::CaseInsensitive))
            return true;
    }
    return false;
}

const Device *Snapshot::resolve(const QString &spec) const
{
    const auto path = devicePath(spec);
    if (path.isEmpty())
        return nullptr;
    // A udev link can point at just one of several devices with the same identifier.
    const Device *found = nullptr;
    for (const auto &device : devices) {
        if (device.matches(spec) || (path != spec && device.matches(path))) {
            if (found)
                return nullptr;
            found = &device;
        }
    }
    return found;
}

Swap &Snapshot::area(const QString &spec)
{
    const Device *device = resolve(spec);
    const QString name = device ? device->path : spec;
    auto &a = swaps[name];
    if (a.path.isEmpty()) {
        a.path = name;
        a.device = device;
        a.file = !device && isSwapFilePath(name);
        a.zram = !a.file && (name.startsWith("/dev/zram") || (device && device->kernel.startsWith("/dev/zram")));
    }
    return a;
}

Inventory &Inventory::instance(const Probe *source)
{
    static const Probe system{Probe::Display};
    static Inventory instance(source ? *source : system);
    return instance;
}

Inventory::Inventory(const Probe &source)
    : probe(source)
{
    // Initialize the KDE translation catalog on the application thread.
    KLocalizedString::languages();
    connect(&pending, &QFutureWatcherBase::finished, this, [this] {
        refreshing = false;
        const auto result = pending.result();
        accessError = result.error;
        if (accessError.isEmpty()) {
            pages = result.pages;
            setup = result.setup;
            privileged = result.privileged;
        }
        Q_EMIT changed();
    });
}

void Inventory::refresh(bool administrator)
{
    if (busy())
        return;
    refreshing = true;
    pending.setFuture(QtConcurrent::run([this, administrator]() -> Result {
        if (!administrator) {
            Snapshot snapshot;
            scan(snapshot, probe);
            return {makePages(snapshot), swapSetup(snapshot).view};
        }
        const auto request = QDBusMessage::createMethodCall("org.kde.PlasmaSwap", "/Swap", "org.kde.PlasmaSwap", "InspectSystem");
        const QDBusReply<QByteArray> reply = QDBusConnection::systemBus().call(request, QDBus::Block, 120000);
        if (reply.error().type() == QDBusError::AccessDenied)
            return {.error = i18n("Authorization denied. The previous results are still shown.")};
        const auto view = QJsonDocument::fromJson(reply.value()).object();
        Result result;
        for (const auto page : {"virtualmemory", "hibernation", "diskencryption", "tpm"}) {
            if (!view[page].isArray() || !view["setup"].isObject())
                return {.error = i18n("Cannot check as administrator. Make sure the Plasma System Extensions service is installed and up to date.")};
            result.pages[page] = view[page].toArray().toVariantList();
        }
        result.setup = view["setup"].toObject().toVariantMap();
        result.privileged = true;
        return result;
    }));
    Q_EMIT changed();
}
