// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "luks.h"
#include <KLocalizedString>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QtEndian>
#include <QSet>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <QTemporaryDir>
#include <libcryptsetup.h>

namespace {
QString repairNotice()
{
    return i18n("Cryptsetup repaired a damaged or outdated copy of the LUKS2 header.");
}

// LUKS2 uses a 4 KiB binary header followed by JSON. The checksum covers both.
bool validCopy(QByteArray copy)
{
    const auto algorithm = copy.mid(72, 32).split('\0').first();
    if (algorithm != "sha256" && algorithm != "sha512")
        return false;
    const auto checksum = copy.mid(448, 64);
    std::memset(copy.data() + 448, 0, 64);
    const auto digest = QCryptographicHash::hash(copy, algorithm == "sha256" ? QCryptographicHash::Sha256 : QCryptographicHash::Sha512);
    return checksum.startsWith(digest);
}

struct RepairCheck {
    QFile disk;
    QMap<qint64, QByteArray> before;

    explicit RepairCheck(const QString &path) : disk(path)
    {
        if (!disk.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            return;
        // The primary size field may itself be damaged. Sample the allowed secondary offsets.
        const auto first = disk.read(512);
        if (first.size() != 512 || first.startsWith(QByteArrayView("LUKS\xba\xbe\0\1", 8)))
            return;
        before.insert(0, first);
        for (qint64 offset = 16384; offset <= 4194304; offset *= 2)
            if (disk.seek(offset))
                before.insert(offset, disk.read(512));
    }

    bool repaired(crypt_device *cd)
    {
        uint64_t size = 0, slotsSize = 0;
        if (!disk.isOpen() || crypt_get_metadata_size(cd, &size, &slotsSize) < 0 || size > 4194304 || size < 16384
            || before.value(0).size() != 512 || before.value(size).size() != 512 || !disk.seek(0))
            return false;
        const auto first = disk.read(512);
        if (!disk.seek(size))
            return false;
        const auto second = disk.read(512);
        if (first.size() != 512 || second.size() != 512 || !first.startsWith("LUKS\xba\xbe")
            || !second.startsWith("SKUL\xba\xbe") || qFromBigEndian<quint64>(first.constData() + 8) != size
            || first.mid(6, 18) != second.mid(6, 18))
            return false;
        // Recovery regenerates the salt of exactly one copy and leaves its peer intact.
        const bool primary = first.mid(104, 64) != before[0].mid(104, 64) && second == before[size];
        const bool secondary = second.mid(104, 64) != before[size].mid(104, 64) && first == before[0];
        if ((!primary && !secondary) || !disk.seek(0))
            return false;
        const auto a = disk.read(size);
        const auto b = disk.read(size);
        return a.size() == qint64(size) && b.size() == qint64(size) && a.startsWith(first) && b.startsWith(second)
            && a.mid(4096) == b.mid(4096) && validCopy(a) && validCopy(b);
    }
};

struct Header {
    bool &repaired;
    crypt_device *cd = nullptr;
    QStringList usable, free, reserved, inactive, recovery;
    QList<int> bound;
    QString type;
    ~Header() { crypt_free(cd); }

    bool grubSlot(int slot) const
    {
        crypt_pbkdf_type pbkdf{};
        if (crypt_keyslot_get_pbkdf(cd, slot, &pbkdf) < 0 || qstrcmp(pbkdf.type, CRYPT_KDF_PBKDF2)
            || (qstrcmp(pbkdf.hash, "sha256") && qstrcmp(pbkdf.hash, "sha512"))
            || qstrcmp(crypt_get_cipher(cd), "aes") || qstrcmp(crypt_get_cipher_mode(cd), "xts-plain64"))
            return false;
        size_t bytes = 0;
        return type == CRYPT_LUKS1 || (!qstrcmp(crypt_keyslot_get_encryption(cd, slot, &bytes), "aes-xts-plain64")
                                       && (bytes == 32 || bytes == 64));
    }

    bool load(const Luks::Volume &v)
    {
        if (v.path.isEmpty() || v.uuid.isEmpty() || crypt_init(&cd, QFile::encodeName(v.path).constData()) < 0)
            return false;
        crypt_set_log_callback(cd, [](int, const char *, void *) {}, nullptr);
        RepairCheck check(v.path);
        if (crypt_load(cd, CRYPT_LUKS, nullptr) < 0)
            return false;
        type = QString::fromLatin1(crypt_get_type(cd));
        const bool modern = type == CRYPT_LUKS2;
        if (modern && check.repaired(cd))
            repaired = true;
        if (QString::fromLatin1(crypt_get_uuid(cd)) != v.uuid)
            return false;
        if ((!modern && type != CRYPT_LUKS1) || !crypt_get_data_offset(cd)
            || (modern && crypt_reencrypt_status(cd, nullptr) != CRYPT_REENCRYPT_NONE))
            return false;
        const int count = crypt_keyslot_max(crypt_get_type(cd));
        const int tokens = modern ? crypt_token_max(CRYPT_LUKS2) : 0;
        if (count <= 0 || tokens < 0)
            return false;
        QMap<uint64_t, uint64_t> areas;
        for (int i = 0; i < count; ++i) {
            const auto status = crypt_keyslot_status(cd, i);
            if (modern && status != CRYPT_SLOT_INACTIVE) {
                uint64_t offset, length;
                if (crypt_keyslot_area(cd, i, &offset, &length) < 0)
                    return false;
                areas.insert(offset, length);
            }
            if (status == CRYPT_SLOT_ACTIVE || status == CRYPT_SLOT_ACTIVE_LAST)
                bound << i;
            const auto number = QString::number(i);
            QStringList assigned;
            for (int t = 0; t < tokens; ++t) {
                const int rc = crypt_token_is_assigned(cd, t, i);
                if (!rc)
                    assigned << QString::number(t);
                else if (rc != -ENOENT)
                    return false;
            }
            if (!assigned.isEmpty())
                reserved << i18n("Slot %1 (tokens %2)", number, assigned.join(", "));
            else if (status == CRYPT_SLOT_INACTIVE)
                free << number;
            else if ((status == CRYPT_SLOT_ACTIVE || status == CRYPT_SLOT_ACTIVE_LAST)
                     && (!modern || crypt_keyslot_get_priority(cd, i) > CRYPT_SLOT_PRIORITY_IGNORE))
                usable << number;
            else
                reserved << i18n("Slot %1 (unavailable)", number);
        }
        for (const auto &n : usable)
            if (v.boot && (!*v.boot || grubSlot(n.toInt())))
                recovery << n;
        inactive = free;
        if (modern && !free.isEmpty()) {
            uint64_t metadata, bytes;
            const int keyBytes = crypt_get_volume_key_size(cd);
            if (keyBytes <= 0 || crypt_get_metadata_size(cd, &metadata, &bytes) < 0)
                return false;
            // LUKS2 stores 4000 stripes per new key, aligned to 4 KiB, after two metadata copies.
            const uint64_t required = ((uint64_t(keyBytes) * 4000 + 4095) / 4096) * 4096;
            uint64_t cursor = 2 * metadata;
            areas.insert(cursor + bytes, 0);
            uint64_t capacity = 0;
            for (auto it = areas.cbegin(); it != areas.cend(); ++it) {
                if (it.key() < cursor)
                    return false;
                capacity += (it.key() - cursor) / required;
                cursor = it.key() + it.value();
            }
            if (capacity < uint64_t(free.size()))
                free.resize(capacity);
        }
        return true;
    }

    QString backup(const Luks::Volume &v, const QString &path) const
    {
        if (crypt_header_backup(cd, nullptr, QFile::encodeName(path).constData()) < 0)
            return {};
        QFile file(path);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(v.dependencies);
        hash.addData(v.boot ? (*v.boot ? "boot" : "data") : "unknown");
        if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file))
            return {};
        return QString::fromLatin1(hash.result().toHex());
    }

    int check(int slot, const char *pass) const
    {
        return crypt_activate_by_passphrase(cd, nullptr, slot, pass, strlen(pass), 0);
    }
};

// GRUB 2.12 grub_password_get reserves two bytes in its 256-byte input buffer.
bool grubInput(const char *pass)
{
    const auto size = strlen(pass);
    return size <= 254 && std::all_of(pass, pass + size, [](unsigned char c) { return c >= 32 && c <= 126; });
}

bool syncPath(const QString &path)
{
    const int fd = open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    const bool synced = fsync(fd) == 0;
    return close(fd) == 0 && synced;
}

QString stale()
{
    return i18n("The device or its settings changed. Refresh and inspect the volume again.");
}
}

namespace {
QString digest(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file))
        return {};
    return QString::fromLatin1(hash.result().toHex());
}

QStringList archives(const QString &directory, const QString &uuid)
{
    QStringList list;
    const auto prefix = "pse-header-" + uuid + "-";
    for (const auto &entry : QDir(directory).entryInfoList({prefix + "*"}, QDir::Files | QDir::NoSymLinks, QDir::Time)) {
        const auto id = entry.fileName().mid(prefix.size());
        if (entry.ownerId() == geteuid() && !(entry.permissions() & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther))
            && QRegularExpression("^[0-9a-f]{64}$").match(id).hasMatch())
            list << id;
    }
    return list;
}

QString headerAction(const Luks::Volume &v, const QString &directory, const QString &stamp, bool restore,
                     int slot, const Luks::Credentials &keys, const std::function<bool()> &stillCurrent, bool &repaired)
{
    QTemporaryDir work(directory + "/pse-luks-XXXXXX");
    Header disk{repaired};
    const auto before = work.filePath("header");
    if (!work.isValid() || !QRegularExpression("^[a-fA-F0-9-]{36}$").match(v.uuid).hasMatch()
        || !disk.load(v) || stamp.isEmpty() || disk.backup(v, before) != stamp || !stillCurrent())
        return stale();
    const auto prefix = directory + "/pse-header-" + v.uuid + "-";
    if (!restore) {
        if (!disk.usable.contains(QString::number(slot)) || disk.check(slot, keys.current) != slot)
            return i18n("Could not verify the passphrase for slot %1.", slot);
        const auto id = digest(before);
        const auto destination = prefix + id;
        if (id.isEmpty() || !QFile::setPermissions(before, QFile::ReadOwner | QFile::WriteOwner)
            || !syncPath(before) || !stillCurrent()
            || (!archives(directory, v.uuid).contains(id) && !QFile::rename(before, destination))
            || !syncPath(directory) || digest(destination) != id
            || utimensat(AT_FDCWD, QFile::encodeName(destination), nullptr, AT_SYMLINK_NOFOLLOW) || !syncPath(destination))
            return i18n("Could not save and verify the protected header backup.");
        return i18n("Header backup verified at %1. Keep it private. A previous passphrase can still unlock this copy.", destination);
    }
    const auto id = QString::fromLatin1(keys.replacement);
    if (!v.offline || v.pinned || v.boot != false || !archives(directory, v.uuid).contains(id))
        return i18n("Restore requires a closed secondary volume and a matching local backup.");
    const auto source = prefix + id;
    const auto copy = work.filePath("restore");
    if (!QFile::copy(source, copy) || digest(copy) != id)
        return i18n("The backup has changed. No header was restored.");
    bool copyRepaired = false;
    Header saved{copyRepaired};
    auto backup = v;
    backup.path = copy;
    if (!saved.load(backup) || copyRepaired || saved.type != disk.type
        || crypt_get_data_offset(saved.cd) != crypt_get_data_offset(disk.cd)
        || crypt_get_sector_size(saved.cd) != crypt_get_sector_size(disk.cd)
        || qstrcmp(crypt_get_cipher(saved.cd), crypt_get_cipher(disk.cd))
        || qstrcmp(crypt_get_cipher_mode(saved.cd), crypt_get_cipher_mode(disk.cd)))
        return i18n("The header backup does not match this volume.");
    // A UUID alone cannot distinguish a reformatted disk from the original.
    char key[512]{};
    int verified = -1;
    for (const auto &number : saved.usable) {
        size_t bytes = sizeof(key);
        const int slot = number.toInt();
        if (crypt_volume_key_get(saved.cd, slot, key, &bytes, keys.current, strlen(keys.current)) == slot
            && crypt_volume_key_verify(disk.cd, key, bytes) == 0) {
            verified = slot;
            break;
        }
    }
    explicit_bzero(key, sizeof(key));
    if (verified < 0)
        return i18n("The backup passphrase or volume key does not match.");
    Header fresh{repaired};
    QFile journal(work.filePath("operation"));
    if (!journal.open(QIODevice::WriteOnly | QIODevice::NewOnly) || journal.write("restore") != 7
        || !journal.flush() || fsync(journal.handle()) || !syncPath(before) || !syncPath(work.path()) || !syncPath(directory)
        || !stillCurrent() || !fresh.load(v) || fresh.backup(v, work.filePath("check")) != stamp)
        return stale();
    work.setAutoRemove(false);
    Header after{repaired};
    if (crypt_header_restore(fresh.cd, nullptr, QFile::encodeName(copy).constData()) < 0 || !after.load(v)
        || after.check(verified, keys.current) != verified || after.usable != saved.usable || after.reserved != saved.reserved)
        return i18n("Could not confirm the restore. Keep the disk closed. The previous header is in %1.", work.path());
    return i18n("Header restored and passphrase verified. The previous header is in %1. Protect this copy.", work.path());
}
}

QVariantMap Luks::inspect(const Volume &v, const QString &directory)
{
    QTemporaryDir work(directory + "/pse-luks-XXXXXX");
    bool repaired = false;
    Header header{repaired};
    QString stamp;
    if (work.isValid() && header.load(v))
        stamp = header.backup(v, work.filePath("header"));
    const auto notice = repaired ? repairNotice() : QString();
    if (stamp.isEmpty())
        return repaired ? QVariantMap{{"notice", notice}} : QVariantMap{};
    return {{"backups", archives(directory, v.uuid)}, {"offline", v.offline}, {"notice", notice}, {"stamp", stamp}, {"version", header.type}, {"available", header.free}, {"usable", header.usable},
            {"bootKnown", v.boot.has_value()}, {"boot", v.boot.value_or(false)}, {"recovery", header.recovery},
            {"reserved", header.reserved}, {"pinned", v.pinned},
            {"cipher", QString::fromLatin1(crypt_get_cipher(header.cd)) + "-" + QString::fromLatin1(crypt_get_cipher_mode(header.cd))},
            {"bits", crypt_get_volume_key_size(header.cd) * 8}};
}

static QString applyCredential(const Luks::Volume &v, const QString &directory, const QString &stamp, const QString &action,
                               int slot, int recovery, const Luks::Credentials &keys, const std::function<bool()> &stillCurrent,
                               bool &repaired, bool &success)
{
    const bool retire = action == "change" || action == "remove";
    const bool add = action == "change" || action == "add";
    Header old{repaired};
    QTemporaryDir work(directory + "/pse-luks-XXXXXX");
    if (!work.isValid() || !old.load(v) || stamp.isEmpty() || old.backup(v, work.filePath("header")) != stamp
        || (action != "keyfile" && (!old.usable.contains(QString::number(slot)) || (!retire && !add && action != "verify")))
        || (action != "keyfile" && !*keys.current) || retire != bool(*keys.recovery) || add != bool(*keys.replacement)
        || (!retire && recovery != -1))
        return stale();
    if (retire && (v.pinned || slot == recovery || !old.usable.contains(QString::number(recovery))))
        return i18n("Keep an independent working passphrase. Check for a fixed startup slot.");
    if (retire && !old.recovery.contains(QString::number(recovery)))
        return i18n("Cannot confirm a separate startup passphrase. Check the boot mounts and recovery slot.");
    const bool grub = add && v.boot.value_or(false) && !old.recovery.isEmpty();
    if ((retire && v.boot.value_or(false) && !grubInput(keys.recovery)) || (grub && !grubInput(keys.replacement)))
        return i18n("For GRUB, use up to 254 printable ASCII characters for the new and recovery passphrases.");
    if (strpbrk(keys.recovery, "\r\n") || strpbrk(keys.replacement, "\r\n"))
        return i18n("Use a single line for each new and recovery passphrase.");
    if (action == "keyfile") {
        slot = crypt_activate_by_passphrase(old.cd, nullptr, CRYPT_ANY_SLOT, keys.current, Luks::startupKeySize, 0);
        if (slot < 0)
            return i18n("The startup key could not unlock this drive.");
    } else if (old.check(slot, keys.current) != slot)
        return i18n("Could not verify the passphrase for slot %1.", slot);
    if (action == "verify" || action == "keyfile") {
        success = true;
        return i18n("Passphrase verified for slot %1.", slot);
    }
    if (retire && (!strcmp(keys.current, keys.recovery) || old.check(recovery, keys.recovery) != recovery))
        return i18n("The recovery passphrase must unlock a different slot and differ from the current passphrase.");
    if (add && old.free.isEmpty())
        return i18n("A free slot is required to add and verify a new passphrase.");
    if (add) {
        // CRYPT_ANY_SLOT skips ignored slots, which still accept explicit unlocks.
        for (int n : old.bound)
            if (const int result = old.check(n, keys.replacement); result != -EPERM)
                return result >= 0 ? i18n("Choose a new passphrase that does not already unlock this volume.")
                                   : i18n("Could not check the new passphrase against slot %1. No passphrases were changed.", n);
    }

    QStringList remaining;
    if (retire) {
        for (int n : old.bound) {
            if (n == slot)
                continue;
            const int result = old.check(n, keys.current);
            if (result == n)
                remaining << QString::number(n);
            else if (result != -EPERM)
                return i18n("Could not check the old passphrase against slot %1. No passphrases were changed.", n);
        }
    }

    Header fresh{repaired};
    if (!stillCurrent() || !fresh.load(v) || fresh.backup(v, work.filePath("check")) != stamp)
        return stale();
    QFile::remove(work.filePath("check"));
    const int next = add ? fresh.free.first().toInt() : -1;
    if (grub && fresh.type == CRYPT_LUKS2) {
        const auto *defaults = crypt_get_pbkdf_type_params(CRYPT_KDF_PBKDF2);
        if (!defaults || crypt_set_pbkdf_type(fresh.cd, defaults) < 0)
            return i18n("Cannot prepare a GRUB passphrase. No passphrases were changed.");
    }
    QFile journal(work.filePath("operation"));
    const auto record = (v.uuid + " " + action + " " + QString::number(slot) + " " + QString::number(next)).toUtf8();
    if (!journal.open(QIODevice::WriteOnly | QIODevice::NewOnly) || journal.write(record) != record.size()
        || !journal.flush() || fsync(journal.handle()) || !syncPath(work.filePath("header"))
        || !syncPath(work.path()) || !syncPath(directory))
        return i18n("Cannot save the recovery record. No passphrases were changed.");
    work.setAutoRemove(false);
    const auto uncertain = [&] {
        return i18n("The change could not be confirmed. Keep the volume open. Verify the slots before restarting. An administrator can check the protected backup in %1.", work.path());
    };
    auto expected = old.usable;
    if (add) {
        if (crypt_keyslot_add_by_passphrase(fresh.cd, next, keys.current, strlen(keys.current),
                                            keys.replacement, strlen(keys.replacement)) != next)
            return uncertain();
        expected << QString::number(next);
    }
    Header staged{repaired};
    if (!staged.load(v) || QSet<QString>(staged.usable.begin(), staged.usable.end()) != QSet<QString>(expected.begin(), expected.end())
        || (grub && !staged.recovery.contains(QString::number(next)))
        || (retire && !staged.recovery.contains(QString::number(recovery)))
        || staged.reserved != old.reserved || (add && staged.check(next, keys.replacement) != next))
        return uncertain();
    if (retire) {
        const auto before = staged.backup(v, work.filePath("staged"));
        Header confirmed{repaired};
        if (before.isEmpty() || (!add && before != stamp) || staged.check(slot, keys.current) != slot
            || staged.check(recovery, keys.recovery) != recovery || !stillCurrent() || !confirmed.load(v)
            || confirmed.backup(v, work.filePath("check")) != before || crypt_keyslot_destroy(confirmed.cd, slot) < 0)
            return uncertain();
        Header final{repaired};
        expected.removeOne(QString::number(slot));
        if (!final.load(v) || !final.inactive.contains(QString::number(slot)) || final.reserved != old.reserved
            || QSet<QString>(final.usable.begin(), final.usable.end()) != QSet<QString>(expected.begin(), expected.end())
            || !final.recovery.contains(QString::number(recovery)) || final.check(recovery, keys.recovery) != recovery || (add && final.check(next, keys.replacement) != next))
            return uncertain();
    }
    if (!stillCurrent())
        return uncertain();
    success = true;
    QString result = add ? i18n("New passphrase verified in slot %1.", next) : i18n("Removed slot %1. Recovery passphrase verified.", slot);
    if (!remaining.isEmpty())
        result += "\n" + i18n("The old passphrase still unlocks this volume using these slots — %1.", remaining.join(", "));
    if (!work.remove())
        result += "\n" + i18n("The change succeeded. Ask an administrator to secure the old header in %1.", work.path());
    return result;
}

QString Luks::apply(const Volume &v, const QString &directory, const QString &stamp, const QString &action,
                    int slot, int recovery, const Credentials &keys, const std::function<bool()> &stillCurrent, bool *success)
{
    bool ok = false;
    bool repaired = false;
    const auto result = action == "backup" || action == "restore"
        ? headerAction(v, directory, stamp, action == "restore", slot, keys, stillCurrent, repaired)
        : applyCredential(v, directory, stamp, action, slot, recovery, keys, stillCurrent, repaired, ok);
    if (success)
        *success = ok;
    return repaired ? repairNotice() + "\n" + result : result;
}
