// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
#include "startup.h"
#include <KLocalizedString>
#include <QDataStream>
#include <QDir>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <fcntl.h>

bool preserveAttributes(const QString &path, int replacement)
{
    // Only replace a labeled file if the replacement retains its exact context.
    const auto name = QFile::encodeName(path);
    constexpr char label[] = "security.selinux";
    char attrs[sizeof(label)];
    const auto length = llistxattr(name, attrs, sizeof(attrs));
    if (!length)
        return true;
    if (length != sizeof(label) || memcmp(attrs, label, sizeof(label)))
        return false;
    if (replacement < 0)
        return true;
    char context[4096], current[4096];
    const auto size = lgetxattr(name, label, context, sizeof(context));
    return size > 0 && ((fgetxattr(replacement, label, current, sizeof(current)) == size && !memcmp(context, current, size))
                       || !fsetxattr(replacement, label, context, size, 0));
}

namespace {
const QString crypttab = "/etc/crypttab", fstab = "/etc/fstab";

bool secure(const QString &path, bool directory = false)
{
    struct stat st{};
    const auto name = QFile::encodeName(path);
    return !lstat(name, &st) && !st.st_uid && !st.st_gid && !(st.st_mode & 0022)
        && (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1
            && !(st.st_mode & 07111) && preserveAttributes(path));
}

QByteArray contents(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    auto data = file.readAll();
    return file.error() == QFile::NoError ? (data.isEmpty() ? QByteArray("") : data) : QByteArray();
}

bool mapping(const Device &d, const Device &parent)
{
    auto id = parent.uuid;
    id.remove('-');
    const auto dm = contents("/sys/dev/block/" + d.number + "/dm/uuid");
    return parent.fs == "crypto_LUKS" && !id.isEmpty() && d.type == "crypt" && d.parents == QStringList{parent.path}
        && (dm.startsWith("CRYPT-LUKS1-" + id.toLatin1() + "-") || dm.startsWith("CRYPT-LUKS2-" + id.toLatin1() + "-"));
}

bool syncDirectory(const QString &path)
{
    const int fd = open(QFile::encodeName(path), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const bool ok = !fsync(fd);
    close(fd);
    return ok;
}

bool create(const QString &path, QByteArrayView bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly, QFile::ReadOwner | QFile::WriteOwner))
        return false;
    if (file.write(bytes.data(), bytes.size()) == bytes.size() && file.flush() && !fsync(file.handle()))
        return true;
    file.remove();
    return false;
}

bool update(const QString &path, const QByteArray &before, const QByteArray &after)
{
    QSaveFile out(path);
    return out.open(QIODevice::WriteOnly) && out.write(after) == after.size() && out.flush()
        && secure(path) && preserveAttributes(path, out.handle()) && !fsync(out.handle()) && contents(path) == before && out.commit();
}

std::optional<QMap<QString, QString>> bootAssignments(const QString &text)
{
    static const QRegularExpression assignment(R"(^([A-Za-z_][A-Za-z_0-9]*)=(.*)$)");
    QMap<QString, QString> options;
    auto pending = options;
    bool command = false, exporting = false, control = false, relevant = false;
    int nesting = 0;
    QString setting;
    const auto finishWord = [&](bool end) {
        if (!command && !exporting) {
            if (setting == "then" || setting == "else" || setting == "elif" || setting == "do") {
                setting.clear();
                return;
            }
            if (setting == "if" || setting == "case" || setting == "for" || setting == "while" || setting == "until")
                ++nesting;
            else if (nesting && (setting == "fi" || setting == "esac" || setting == "done"))
                --nesting;
        }
        const auto match = assignment.match(setting);
        if (match.hasMatch()) {
            const auto name = match.captured(1);
            relevant |= name == "GRUB_CMDLINE_LINUX" || name == "GRUB_CMDLINE_LINUX_DEFAULT" || name == "RESUME";
            control |= nesting > 0;
            // Propagate uncertainty if a later setting uses this conditional value.
            pending[name] = control ? QStringLiteral("$") : match.captured(2);
        } else if (setting == "export")
            exporting = true;
        else if (setting == "readonly")
            control = true;
        else if (!setting.isEmpty() && !exporting)
            command = true;
        setting.clear();
        if (end) {
            // Assignments attached to a command do not persist in the shell.
            if (command)
                pending = options;
            else
                options = pending;
            command = exporting = false;
        }
    };
    QChar quote;
    const auto lines = text.split('\n');
    for (qsizetype n = 0; n < lines.size(); ++n) {
        auto line = lines[n];
        bool continued = false;
        for (qsizetype i = 0; i < line.size(); ++i) {
            const auto c = line[i];
            if (c == '\\' && quote != '\'') {
                if (++i == line.size()) {
                    continued = true;
                    break;
                }
                setting += line[i];
            } else if (!quote.isNull() && quote == c) {
                quote = {};
            } else if (quote.isNull() && (c == '\'' || c == '"')) {
                quote = c;
            } else if (quote != '\'' && c == '$') {
                // A shell continuation may split the variable name or extend its suffix.
                static const QRegularExpression splitName(R"(^\$\{?[a-zA-Z0-9_]*\\$)");
                while (n + 1 < lines.size() && line.endsWith('\\') && splitName.matchView(QStringView(line).mid(i)).hasMatch()) {
                    line.chop(1);
                    line += lines[++n];
                }
                static const QRegularExpression reference(R"(\$(?:\{([A-Za-z_][A-Za-z_0-9]*)\}|([A-Za-z_][A-Za-z_0-9]*)))");
                const auto token = reference.match(line, i, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
                if (token.hasMatch()) {
                    setting += pending.value(token.captured(1) + token.captured(2));
                    if (setting.size() > 1024 * 1024)
                        return std::nullopt;
                    i = token.capturedEnd() - 1;
                } else {
                    setting += c;
                }
            } else if (quote.isNull() && setting.isEmpty() && c == '#') {
                break;
            } else if (quote.isNull() && (c == '&' || c == '|')) {
                control = true;
                finishWord(true);
            } else if (quote.isNull() && (c.isSpace() || c == ';')) {
                finishWord(c == ';');
            } else {
                setting += c;
            }
        }
        if (continued)
            continue;
        if (!quote.isNull()) {
            setting += ' ';
            continue;
        }
        finishWord(true);
        // Do not infer the outcome of shell control flow or immutable declarations.
        if (control && relevant)
            return std::nullopt;
        control = relevant = false;
    }
    return options;
}
}

void Luks::Startup::plan(const Snapshot &s, const Device &disk, Volume &v)
{
    const auto &e = s.evidence;
    v.root = s.suppliesRoot(disk);
    if (v.root)
        v.bootIssue = i18n("Startup unlock needs a direct LUKS2 system drive, a separate boot partition and no fixed key slot.");
    if (v.boot != false || v.pinned || s.loopBacked(&disk) || !disk.mounts.isEmpty()
        || (disk.type != "disk" && disk.type != "part") || !e.fstab.error.isEmpty()
        || !QRegularExpression("^[a-f0-9-]{36}$").match(disk.uuid).hasMatch())
        return;
    if (disk.type == "part") {
        const auto *parent = s.resolve(disk.parents.value(0));
        if (disk.parents.size() != 1 || !parent || parent->type != "disk")
            return;
    } else if (!disk.parents.isEmpty()) {
        return;
    }
    const Device *root = nullptr, *child = nullptr;
    for (const auto &d : s.devices) {
        if (d.mounts.contains("/"))
            root = &d;
        if (d.parents.contains(disk.path)) {
            if (child || !mapping(d, disk) || d.fs != "ext4")
                return;
            child = &d;
        }
    }
    if (v.root) {
        if (root && root == child && root->mounts == QStringList{"/"})
            v.bootIssue = checkBoot(s, *root, v);
        return;
    }
    if (!root || root == child || root == &disk)
        return;
    if (child) {
        for (const auto &d : s.devices)
            if (d.parents.contains(child->path))
                return;
        for (const auto &path : child->mounts)
            if (!path.startsWith("/mnt/") && !path.startsWith("/media/"))
                return;
    }
    const auto name = "pse-" + disk.uuid;
    const auto mapper = "/dev/mapper/" + name;
    const auto mount = "/mnt/" + name;
    key = "/etc/" + name + ".key";
    // Only literal kernel arguments count, not comments or other GRUB settings.
    QString bootOptions = e.commandLine.text;
    for (const auto &line : e.kernelCmdline.text.split('\n'))
        if (!line.trimmed().startsWith('#'))
            bootOptions += " " + line;
    const auto grub = bootAssignments(e.grub.text);
    const auto resume = bootAssignments(e.initResume.text);
    if (!grub || !resume)
        return;
    const auto grubArgs = grub->value("GRUB_CMDLINE_LINUX") + " " + grub->value("GRUB_CMDLINE_LINUX_DEFAULT");
    if ((grubArgs + " " + resume->value("RESUME")).contains(QRegularExpression("[$`]")))
        return;
    bootOptions += " " + grubArgs;
    const auto args = bootOptions + " " + resume->value("RESUME");
    const auto references = [&](const QString &id, bool uuid = false) {
        if (id.isEmpty())
            return false;
        const auto token = QRegularExpression::escape(id);
        const auto pattern = uuid ? "(?i)(?<![a-f0-9])" + token + "(?![a-f0-9])"
                                  : R"((?:^|[\s=,:"']))" + token + R"((?=$|[\s=,:"']))";
        return args.contains(QRegularExpression(pattern));
    };
    static const QRegularExpression alias(R"((?:^|[\s=,:"'])(/dev/disk/by-[^\s,"']+))");
    auto aliases = alias.globalMatch(args);
    while (aliases.hasNext()) {
        auto spec = aliases.next().captured(1);
        for (;;) {
            const auto *device = s.resolve(spec);
            if (device == &disk || disk.matches(spec) || (child && (device == child || child->matches(spec))))
                return;
            const auto separator = spec.lastIndexOf(':');
            if (device || separator < 0)
                break;
            spec.truncate(separator);
        }
    }
    const auto labelReference = [&](const QString &tag, const QString &label) {
        return !label.isEmpty() && (references(tag + label) || references(tag + '"' + label + '"')
                                   || references(tag + '\'' + label + '\''));
    };
    if (!e.initResume.error.isEmpty() || !e.resume.error.isEmpty() || e.resume.text == disk.number
        || references(disk.number) || (child && references(child->number))
        || labelReference("LABEL=", disk.label) || labelReference("PARTLABEL=", disk.partLabel)
        || (child && labelReference("LABEL=", child->label))
        || references(disk.uuid, true) || references(disk.kernel) || references(disk.partUuid, true)
        || (child && (references(child->path) || references(child->kernel) || references(child->uuid, true)
                      || e.resume.text == child->number)))
        return;
    if (child) {
        for (const auto &swap : s.swaps)
            if (swap.device == child || s.resolve(swap.backing) == child)
                return;
    }
    crypt = contents(crypttab);
    mounts = contents(fstab);
    if (mounts.isNull() || (crypt.isNull() && !e.crypttab.text.isNull())
        || crypt.trimmed() != e.crypttab.text.toUtf8() || mounts.trimmed() != e.fstab.text.toUtf8()
        || crypt.contains('\0') || mounts.contains('\0'))
        return;
    QDataStream stamp(&v.dependencies, QIODevice::Append);
    stamp << crypt << mounts;
    const auto unlock = (name + " UUID=" + disk.uuid + " " + key + " luks,nofail,headless=yes,x-systemd.device-timeout=10s").toUtf8();
    const auto attach = (mapper + " " + mount + " ext4 defaults,nofail").toUtf8();
    const QByteArray check = " 0 2";
    summary = i18n("Check the existing crypttab and fstab entries. Only matching optional startup settings can be changed here.");
    int unlockRow = -1, mountRow = -1;
    auto c = crypt.split('\n'), f = mounts.split('\n');
    bool unlockOn = false, mountOn = false;
    for (int i = 0; i < c.size(); ++i) {
        const auto fields = c[i].simplified().split(' ');
        if (fields.first().startsWith('#') || fields.first().isEmpty())
            continue;
        if (c[i].simplified() == unlock || c[i].simplified() == unlock + ",noauto") {
            unlockOn = c[i].simplified() == unlock;
            if (unlockRow >= 0)
                return;
            unlockRow = i;
            continue;
        }
        if (fields[0] == name || fields.size() < 2 || c[i].contains(key.toUtf8())
            || (child && child->path == "/dev/mapper/" + fields[0]))
            return;
        const auto *source = s.resolve(fields[1]);
        if (source == &disk)
            return;
        if (!source) {
            static const QRegularExpression uuid("^UUID=[a-fA-F0-9]{8}(?:-[a-fA-F0-9]{4}){3}-[a-fA-F0-9]{12}$");
            if (!uuid.match(fields[1]).hasMatch() || !fields.value(3).split(',').contains("nofail"))
                return;
            for (const auto &device : s.devices)
                if (device.uuid.compare(fields[1].mid(5), Qt::CaseInsensitive) == 0)
                    return;
        }
    }
    for (int i = 0; i < f.size(); ++i) {
        const auto fields = f[i].simplified().split(' ');
        if (fields.first().startsWith('#') || fields.first().isEmpty())
            continue;
        auto row = f[i].simplified();
        if (row.startsWith(attach + ",x-systemd.device-timeout=15s"))
            row.remove(attach.size(), QByteArrayLiteral(",x-systemd.device-timeout=15s").size());
        if (row == attach + check || row == attach + ",noauto" + check) {
            mountOn = row == attach + check;
            if (mountRow >= 0)
                return;
            mountRow = i;
        } else if (fields.size() < 4 || f[i].contains(name.toUtf8()) || s.resolve(fields[0]) == &disk
                   || disk.matches(fields[0]) || (child && (child->matches(fields[0]) || s.resolve(fields[0]) == child))
                   || fields[0].contains(39) || fields[0].contains('\\') || fields[0].contains('"'))
            return;
    }
    if ((unlockRow < 0) != (mountRow < 0) || unlockOn != mountOn)
        return;
    if (!child) {
        QDir holders("/sys/dev/block/" + disk.number + "/holders");
        v.offline = unlockRow < 0 && holders.exists() && holders.isReadable() && holders.isEmpty();
        summary = unlockRow < 0 ? i18n("Unlock the disk first to set up automatic mounting.")
            : unlockOn ? i18n("Configured to mount at %1. Unlock the disk to edit startup.", mount)
                                     : i18n("Automatic mounting is off. Unlock the disk to edit startup.");
        return;
    }
    static const QRegularExpression disabled(R"((?:^|[\s"'])(?:fstab|luks(?:\.crypttab)?)=["']?(?:0|no|off|false)(?=$|[\s"']))",
                                             QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression allowlist(R"((?:^|[\s"'])luks\.(?:uuid|name)=["']?[^\s"']+)");
    if (!unlockOn && (bootOptions.contains(disabled) || bootOptions.contains(allowlist))) {
        summary = i18n("Boot options disable automatic unlocking or mounting.");
        return;
    }
    const auto *parent = s.resolve(root->parents.value(0));
    struct stat etc{};
    summary = i18n("A protected key needs an encrypted ext4 system volume with /etc on it.");
    if (!parent || parent == &disk || !mapping(*root, *parent) || root->fs != "ext4" || stat("/etc", &etc)
        || root->number != QString::number(major(etc.st_dev)) + ":" + QString::number(minor(etc.st_dev)))
        return;
    summary = i18n("Check the startup files, mapping name, mount folder and key permissions before making changes.");
    const auto entries = QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot;
    if (!secure("/etc", true) || !secure("/mnt", true) || !secure(fstab) || (!crypt.isNull() && !secure(crypttab))
        || (QFileInfo::exists(mapper) && child->path != mapper)
        || (!child->mounts.contains(mount) && (QFileInfo(mount).isSymLink()
            || (QFileInfo::exists(mount) && (!secure(mount, true) || !QDir(mount).isEmpty(entries))))))
        return;
    if (!unlockOn) {
        struct stat file{};
        if (lstat(QFile::encodeName(key), &file)) {
            if (errno != ENOENT || unlockRow >= 0)
                return;
            enroll = true;
        } else {
            if (!secure(key) || (file.st_mode & 0077) || file.st_dev != etc.st_dev || file.st_size != startupKeySize) {
                summary = i18n("Check %1. The startup key must be a private 39-byte file owned by root on the encrypted system drive.", key);
                return;
            }
            QDataStream out(&keyIdentity, QIODevice::WriteOnly);
            out << quint64(file.st_dev) << quint64(file.st_ino) << qint64(file.st_ctim.tv_sec) << qint64(file.st_ctim.tv_nsec);
        }
    }
    if (unlockRow < 0) {
        nextCrypt = crypt + (crypt.isEmpty() || crypt.endsWith('\n') ? "" : "\n") + unlock + "\n";
        nextMounts = mounts + (mounts.endsWith('\n') ? "" : "\n") + attach + check + "\n";
        action = "start";
    } else {
        const bool enabled = unlockOn;
        for (auto *row : {&c[unlockRow], &f[mountRow]}) {
            const auto options = row->simplified().split(' ').at(3);
            row->replace(row->lastIndexOf(options), options.size(), enabled ? options + ",noauto" : options.chopped(7));
        }
        nextCrypt = c.join('\n');
        nextMounts = f.join('\n');
        action = enabled ? "stop" : "start";
    }
    if (!QFileInfo::exists("/usr/lib/systemd/system-generators/systemd-cryptsetup-generator") && action == "start") {
        action.clear();
        summary = i18n("Install systemd-cryptsetup to enable automatic mounting.");
        return;
    }
    summary = action == "stop"
        ? i18n("Configured to mount at %1. Disabling startup leaves the key and current mounts in place.", mount)
        : i18n("Off. Enable to unlock with %1 and mount at %2 from the next boot. Startup continues if the drive is missing.", key, mount);
    if (!enroll && unlockRow < 0)
        summary += " " + i18n("Verify and reuse the existing startup key? This keeps your current keys and uses no additional slot.");
    if (enroll)
        summary += " " + i18n("This adds a key to the disk. Anyone who can read the key can unlock it.");
}

QString Luks::Startup::apply(const Volume &v, const QString &stamp, int slot, Credentials &keys,
                             const std::function<bool()> &stillCurrent) const
{
    bool ok = false;
    const auto verify = Luks::apply(v, "/var/lib", stamp, "verify", slot, -1, keys, stillCurrent, &ok);
    if (!ok)
        return verify;
    auto report = verify + "\n";
    QTemporaryDir journal("/var/lib/pse-startup-XXXXXX");
    if (!journal.isValid() || !create(journal.filePath("fstab"), mounts)
        || (!crypt.isNull() && !create(journal.filePath("crypttab"), crypt))
        || !create(journal.filePath("operation"), (action + " " + v.uuid).toUtf8())
        || !syncDirectory(journal.path()) || !syncDirectory("/var/lib") || !stillCurrent())
        return report + i18n("Could not stage startup settings. Refresh and try again.");
    journal.setAutoRemove(false);
    const auto failed = i18n("Check /etc/crypttab, /etc/fstab and %1 before restarting. The original settings are in %2.", key, journal.path());
    const auto keyMatches = [&] {
        Credentials saved;
        QFile file(key);
        return secure(key) && !(QFileInfo(key).permissions() & (QFile::ReadGroup | QFile::ReadOther))
            && file.open(QIODevice::ReadOnly) && file.size() == startupKeySize && file.read(saved.current, startupKeySize) == startupKeySize
            && !memcmp(saved.current, keys.replacement, startupKeySize);
    };
    if (enroll) {
        if (!keys.generate() || !create(key, QByteArrayView(keys.replacement, strlen(keys.replacement))))
            return report + failed;
        if (!syncDirectory("/etc")) {
            if (keyMatches())
                QFile::remove(key);
            return report + failed;
        }
        report += Luks::apply(v, "/var/lib", stamp, "add", slot, -1, keys,
                              [&] { return stillCurrent() && keyMatches(); }, &ok) + "\n";
        if (!ok) {
            // Keep the key whenever the header write is uncertain.
            const auto after = inspect(v, "/var/lib");
            if (!after["notice"].toString().isEmpty())
                report += after["notice"].toString() + "\n";
            if (after["stamp"].toString() == stamp && keyMatches() && QFile::remove(key))
                syncDirectory("/etc");
            return report + failed;
        }
    } else if (action == "start") {
        Credentials saved;
        QFile source(key);
        const int fd = open(QFile::encodeName(key), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0)
            return report + failed;
        if (!source.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            close(fd);
            return report + failed;
        }
        if (!stillCurrent() || source.size() != startupKeySize || source.read(saved.current, startupKeySize) != startupKeySize)
            return report + failed;
        report += Luks::apply(v, "/var/lib", stamp, "keyfile", -1, -1, saved, stillCurrent, &ok) + "\n";
        if (!ok)
            return report + failed;
        memcpy(keys.replacement, saved.current, startupKeySize);
    }
    if (!stillCurrent() || (action == "start" && !keyMatches()))
        return report + failed;
    if (!(crypt.isNull() ? create(crypttab, nextCrypt) : update(crypttab, crypt, nextCrypt)))
        return report + failed;
    if (!update(fstab, mounts, nextMounts)) {
        if (crypt.isNull()) {
            if (contents(crypttab) == nextCrypt)
                QFile::remove(crypttab);
        } else {
            update(crypttab, nextCrypt, crypt);
        }
        syncDirectory("/etc");
        return report + failed;
    }
    if (!syncDirectory("/etc") || contents(crypttab) != nextCrypt || contents(fstab) != nextMounts)
        return report + failed;
    return report + i18n("Startup settings saved for the next boot. Current mounts are unchanged. Previous settings are in %1.", journal.path());
}
