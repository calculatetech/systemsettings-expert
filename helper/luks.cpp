// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "luks.h"
#include <KLocalizedString>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QLibrary>
#include <QFile>
#include <QRegularExpression>
#include <QtEndian>
#include <QSet>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <QTemporaryDir>
#include <fido.h>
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

crypt_token_validate_func validator(bool fido)
{
    const auto path = QString::fromLocal8Bit(crypt_token_external_path());
    const auto file = path + (fido ? "/libcryptsetup-token-systemd-fido2.so" : "/libcryptsetup-token-systemd-tpm2.so");
    if (path.isEmpty() || !QFileInfo::exists(file))
        return nullptr;
    return reinterpret_cast<crypt_token_validate_func>(QLibrary::resolve(file, "cryptsetup_token_validate"));
}

struct Header {
    bool &repaired;
    crypt_device *cd = nullptr;
    QStringList usable, free, reserved, inactive, recovery;
    QList<int> bound;
    QString type;
    ~Header() { crypt_free(cd); }

    struct Token {
        int slot;
        bool pin, dedicated;
    };
    QMap<int, Token> tpm, fido;
    QMap<int, QJsonObject> records;
    QStringList unknownTokens, unknownKeys;
    bool tokenSpace = false;

    static bool encoded(const QJsonValue &field, bool hex)
    {
        const auto values = field.isArray() ? field.toArray() : QJsonArray{field};
        return !values.isEmpty() && std::all_of(values.begin(), values.end(), [hex](const QJsonValue &value) {
            const auto text = value.toString().toLatin1();
            return !text.isEmpty() && (hex ? QByteArray::fromHex(text).toHex() == text.toLower()
                                         : bool(QByteArray::fromBase64Encoding(text, QByteArray::AbortOnBase64DecodingErrors)));
        });
    }

    void readTokens(int count)
    {
        for (int id = 0; id < count; ++id) {
            const char *json = nullptr;
            if (crypt_token_status(cd, id, nullptr) == CRYPT_TOKEN_INACTIVE) {
                tokenSpace = true;
                continue;
            }
            const auto data = crypt_token_json_get(cd, id, &json) >= 0 ? QJsonDocument::fromJson(json).object() : QJsonObject{};
            records.insert(id, data);
            const bool key = data["type"] == "systemd-fido2";
            if (!data.isEmpty() && !key && data["type"] != "systemd-tpm2")
                continue;
            const auto validate = validator(key);
            const auto slotsArray = data["keyslots"].toArray();
            bool ok = false;
            const int slot = slotsArray.at(0).toString().toInt(&ok);
            const auto pcrs = data["tpm2-pcrs"].toArray();
            const auto pin = data[key ? "fido2-clientPin-required" : "tpm2-pin"];
            const bool valid = key
                ? pin.isBool() && data["fido2-up-required"] == true && data["fido2-uv-required"].isBool()
                    && data["fido2-rp"] == "io.systemd.cryptsetup"
                    && data["fido2-credential"].isString() && encoded(data["fido2-credential"], false)
                    && data["fido2-salt"].isString() && encoded(data["fido2-salt"], false)
                : (pin.isUndefined() || pin.isBool()) && encoded(data["tpm2-blob"], false) && encoded(data["tpm2-policy-hash"], true)
                    && data["tpm2-pcrs"].isArray() && std::none_of(pcrs.begin(), pcrs.end(), [](const QJsonValue &pcr) {
                    return pcr.toInt(-1) < 0 || pcr.toInt() >= 24;
                });
            if (!valid || !json || (validate && validate(cd, json) != 0) || !ok || !bound.contains(slot) || crypt_token_is_assigned(cd, id, slot)) {
                if (key || data.isEmpty())
                    unknownKeys << QString::number(id);
                if (!key)
                    unknownTokens << QString::number(id);
                continue;
            }
            // Without the validator we can show the declared PIN, but cannot safely retire the slot.
            bool dedicated = validate && slotsArray.size() == 1;
            for (int other = 0; other < count; ++other)
                if (other != id && crypt_token_is_assigned(cd, other, slot) != -ENOENT)
                    dedicated = false;
            (key ? fido : tpm).insert(id, {slot, pin.toBool(), dedicated});
        }
    }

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
        readTokens(tokens);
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

void Luks::probeSecurityKey(Volume &v)
{
    if (!v.offline || v.root || v.boot != false || v.pinned)
        return;
    QProcess tool;
    tool.start("/usr/bin/systemd-cryptenroll", {"--version"});
    if (tool.waitForFinished(3000) && tool.exitStatus() == QProcess::NormalExit && !tool.exitCode()) {
        const auto build = tool.readAllStandardOutput();
        v.keyTool = build.split(' ').value(1).toInt() >= 257 && build.contains("+FIDO2");
    }
    fido_init(0);
    auto devices = fido_dev_info_new(2);
    if (!devices)
        return;
    size_t count = 0;
    QByteArray path;
    if (fido_dev_info_manifest(devices, 2, &count) == FIDO_OK && count == 1)
        path = fido_dev_info_path(fido_dev_info_ptr(devices, 0));
    fido_dev_info_free(&devices, 2);
    struct stat st;
    if (!QRegularExpression("^/dev/hidraw[0-9]+$").match(QString::fromLatin1(path)).hasMatch()
        || lstat(path, &st) || !S_ISCHR(st.st_mode) || st.st_uid)
        return;
    auto dev = fido_dev_new();
    auto info = fido_cbor_info_new();
    if (dev && info && fido_dev_set_timeout(dev, 3000) == FIDO_OK && fido_dev_open(dev, path) == FIDO_OK) {
        if (fido_dev_is_fido2(dev) && fido_dev_get_cbor_info(dev, info) == FIDO_OK) {
            bool secret = false, touch = true;
            for (size_t i = 0; i < fido_cbor_info_extensions_len(info); ++i)
                if (!strcmp(fido_cbor_info_extensions_ptr(info)[i], "hmac-secret"))
                    secret = true;
            for (size_t i = 0; i < fido_cbor_info_options_len(info); ++i)
                if (!strcmp(fido_cbor_info_options_name_ptr(info)[i], "up"))
                    touch = fido_cbor_info_options_value_ptr(info)[i];
            if (secret && touch) {
                v.keyDevice = path;
                v.keyPin = fido_dev_has_pin(dev);
                QDataStream stamp(&v.dependencies, QIODevice::Append);
                stamp << path << quint64(st.st_rdev) << quint64(st.st_ino) << v.keyPin;
            }
        }
        fido_dev_close(dev);
    }
    fido_cbor_info_free(&info);
    fido_dev_free(&dev);
}

static bool providerReady(const Luks::Volume &v, bool fido)
{
    return validator(fido) && (fido ? !v.keyDevice.isEmpty() : !access("/dev/tpmrm0", R_OK | W_OK));
}

static bool enroll(const Luks::Volume &v, const Luks::Credentials &keys, bool fido, bool firmware)
{
    // Only links to inherited descriptors can remain after a crash.
    QTemporaryDir dir("/run/pse-XXXXXX");
    auto write = [&](QFile &file, const QString &name, const char *value) {
        const int fd = ::open(QFile::encodeName(dir.path()), O_TMPFILE | O_RDWR, 0600);
        if (fd < 0)
            return false;
        if (!file.open(fd, QIODevice::WriteOnly, QFile::AutoCloseHandle)) {
            close(fd);
            return false;
        }
        return file.write(value) == qint64(strlen(value)) && file.flush()
            && QFile::link("/proc/self/fd/" + QString::number(fd), dir.filePath(name));
    };
    QFile key, code;
    const bool pin = *keys.replacement;
    if (!dir.isValid() || !write(key, "key", keys.current) || (!fido && pin && !write(code, "cryptenroll.new-tpm2-pin", keys.replacement)))
        return false;
    const auto fifo = QFile::encodeName(dir.filePath("cryptenroll.fido2-pin"));
    QStringList args{"--unlock-key-file=" + dir.filePath("key")};
    if (fido) {
        if (pin ? mkfifo(fifo, 0600) : mkdir(fifo, 0700))
            return false;
        args << "--fido2-device=" + QString::fromLatin1(v.keyDevice) << "--fido2-parameters-in-header=yes"
             << "--fido2-with-user-presence=yes" << "--fido2-with-user-verification=no"
             << (pin ? "--fido2-with-client-pin=yes" : "--fido2-with-client-pin=no");
    } else {
        args << "--tpm2-device=/dev/tpmrm0" << (firmware ? "--tpm2-pcrs=0:sha256+7:sha256" : "--tpm2-pcrs=7:sha256")
             << "--tpm2-public-key=" << "--tpm2-pcrlock=" << (pin ? "--tpm2-with-pin=yes" : "--tpm2-with-pin=no");
    }
    QProcess process;
    QProcessEnvironment env;
    env.insert("CREDENTIALS_DIRECTORY", dir.path());
    process.setProcessEnvironment(env);
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    process.start("/usr/bin/systemd-cryptenroll", args << v.path);
    if (!process.waitForStarted(3000))
        return false;
    if (fido && pin) {
        // cryptenroll rereads the credential on a wrong PIN. Allow exactly one read.
        QElapsedTimer timer;
        timer.start();
        int fd;
        while ((fd = open(fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
            if (errno != ENXIO || timer.hasExpired(60000) || process.waitForFinished(20))
                return false;
        const auto size = strlen(keys.replacement);
        const bool sent = !unlink(fifo) && !mkdir(fifo, 0700) && ::write(fd, keys.replacement, size) == ssize_t(size);
        close(fd);
        if (!sent)
            return false;
    }
    return process.waitForFinished(120000) && process.exitStatus() == QProcess::NormalExit && !process.exitCode();
}

static int activate(crypt_device *cd, const char *name, int token, const char *pin, QByteArray device)
{
    return crypt_activate_by_token_pin(cd, name, device.isEmpty() ? "systemd-tpm2" : "systemd-fido2",
                                       token, *pin ? pin : nullptr, strlen(pin), device.isEmpty() ? nullptr : device.data(), 0);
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
    QVariantMap result{{"root", v.root}, {"bootIssue", v.bootIssue}, {"fidoPin", v.keyPin},
            {"tpmTool", !access("/usr/bin/systemd-cryptenroll", X_OK)}, {"fidoTool", v.keyTool},
            {"tokenSpace", header.tokenSpace}, {"backups", archives(directory, v.uuid)}, {"offline", v.offline}, {"notice", notice}, {"stamp", stamp}, {"version", header.type}, {"available", header.free}, {"usable", header.usable},
            {"bootKnown", v.boot.has_value()}, {"boot", v.boot.value_or(false)}, {"recovery", header.recovery},
            {"reserved", header.reserved}, {"pinned", v.pinned},
            {"cipher", QString::fromLatin1(crypt_get_cipher(header.cd)) + "-" + QString::fromLatin1(crypt_get_cipher_mode(header.cd))},
            {"bits", crypt_get_volume_key_size(header.cd) * 8}};
    for (bool key : {false, true}) {
        const QString prefix = key ? "fido" : "tpm";
        const auto &tokens = key ? header.fido : header.tpm;
        QStringList ids, pins, removable, policies;
        for (auto it = tokens.cbegin(); it != tokens.cend(); ++it) {
            const auto id = QString::number(it.key());
            ids << id;
            if (it->pin)
                pins << id;
            if (it->dedicated)
                removable << id;
            if (!key) {
                const auto record = header.records.value(it.key());
                QStringList pcrs;
                for (const auto &pcr : record["tpm2-pcrs"].toArray())
                    pcrs << QString::number(pcr.toInt());
                policies << (pcrs.isEmpty() ? i18n("No fixed PCRs") : i18n("PCRs %1 (%2)", pcrs.join(", "), record["tpm2-pcr-bank"].toString(i18n("Unknown"))));
            }
        }
        result.insert(prefix + "Ids", ids);
        result.insert(prefix + "Pins", pins);
        result.insert(prefix + "Remove", removable);
        result.insert(prefix + "Unknown", key ? header.unknownKeys : header.unknownTokens);
        result.insert(prefix + "Ready", providerReady(v, key));
        if (!key)
            result.insert("tpmPolicies", policies);
    }
    return result;
}

static QString applyCredential(const Luks::Volume &v, const QString &directory, const QString &stamp, const QString &action,
                               int slot, int recovery, const Luks::Credentials &keys, const std::function<bool()> &stillCurrent,
                               bool &repaired, bool &success)
{
    const bool retire = action == "change" || action == "remove";
    const bool add = action == "change" || action == "add";
    Header old{repaired};
    QTemporaryDir work(directory + "/pse-luks-XXXXXX");
    if (!work.isValid() || !old.load(v) || stamp.isEmpty() || old.backup(v, work.filePath("header")) != stamp)
        return stale();
    const bool startup = action == "boot-enroll" || action == "boot-pin" || action == "boot-remove";
    const bool fido = action == "fido-enroll" || action == "fido-remove" || action == "fido-unlock";
    const bool setup = action == "tpm-enroll" || action == "tpm-pin" || action == "boot-enroll" || action == "boot-pin" || action == "fido-enroll";
    const bool forget = action == "tpm-remove" || action == "boot-remove" || action == "fido-remove";
    const bool token = action == "tpm-unlock" || action == "fido-unlock";
    const bool open = token || action == "unlock";
    // For data TPM setup only, the optional index selects the extra PCR.
    const bool firmware = setup && !startup && !fido && recovery == 0;
    const auto &methods = fido ? old.fido : old.tpm;
    if (setup || forget || open) {
        const bool needsPin = action == "tpm-pin" || action == "boot-pin" || (fido && setup && v.keyPin);
        if (startup != v.root || (startup ? v.offline || !v.bootIssue.isEmpty() : !v.offline)
            || v.boot != false || v.pinned || old.type != CRYPT_LUKS2
            || *keys.recovery || (!token && (!*keys.current || !old.usable.contains(QString::number(slot))))
            || ((forget || token) ? !methods.contains(recovery) : recovery != -1 && !firmware)
            || (token && (slot != -1 || bool(*keys.current) != methods[recovery].pin))
            || (forget && !methods[recovery].dedicated) || needsPin != bool(*keys.replacement))
            return stale();
        if (startup && !grubInput(keys.current))
            return i18n("Use a recovery passphrase of up to 254 printable ASCII characters for startup.");
        if ((setup || token) && !providerReady(v, fido))
            return fido ? i18n("Connect one compatible security key and install the systemd FIDO2 plug-in.")
                        : i18n("Check the TPM and install systemd-cryptsetup, or use your passphrase.");
        if (setup && (!methods.isEmpty() || !(fido ? old.unknownKeys : old.unknownTokens).isEmpty() || old.free.isEmpty()
                      || !old.tokenSpace || access("/usr/bin/systemd-cryptenroll", X_OK) || (fido && !v.keyTool)))
            return i18n("Check the enrollment tool, existing unlock methods and available slots.");
        if (fido && (setup || token)) {
            const auto pin = QByteArrayView(token ? keys.current : keys.replacement);
            if (pin.size() > 63 || !pin.isValidUtf8() || pin.contains('\n') || pin.contains('\r'))
                return i18n("Enter the current security key PIN.");
        }
        if (!fido && setup && *keys.replacement && (strlen(keys.replacement) < 4 || strlen(keys.replacement) > 64
            || strspn(keys.replacement, "0123456789") != strlen(keys.replacement)))
            return i18n("Use 4 to 64 digits for your PIN.");
        if (open) {
            // Startup::plan checks this name against crypttab and fstab.
            const auto name = ("pse-" + v.uuid).toLatin1();
            if (!stillCurrent() || crypt_status(old.cd, name.constData()) != CRYPT_INACTIVE)
                return stale();
            const int result = token ? activate(old.cd, name.constData(), recovery, keys.current, fido ? v.keyDevice : QByteArray())
                : crypt_activate_by_passphrase(old.cd, name.constData(), slot, keys.current, strlen(keys.current), 0);
            if (fido && result < 0)
                return i18n("Could not unlock the drive. Check the key and PIN or use your passphrase. Too many incorrect PINs can block the key.");
            if (result < 0)
                return token ? i18n("TPM unlock failed. Check the PIN or use your passphrase. Firmware or Secure Boot settings may have changed.")
                             : i18n("Could not unlock the drive with this passphrase.");
            success = true;
            return i18n("Unlocked as /dev/mapper/%1. The drive is ready to mount.", QString::fromLatin1(name));
        }
    } else if ((action != "keyfile" && (!old.usable.contains(QString::number(slot)) || (!retire && !add && action != "verify")))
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
    const int next = add ? fresh.free.first().toInt() : recovery;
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
    if (setup || forget) {
        if (!stillCurrent()) {
            work.setAutoRemove(true);
            return stale();
        }
        const auto failure = fido
            ? i18n("Could not confirm the security key change. Check the drive and PIN before retrying. Too many incorrect PINs can block the key. The protected backup is in %1.", work.path())
            : i18n("Could not confirm the TPM change. Check the unlock methods before retrying. An administrator can check the protected backup in %1.", work.path());
        if (setup) {
            if (!enroll(v, keys, fido, firmware))
                return failure;
        } else {
            if (crypt_keyslot_destroy(fresh.cd, methods[recovery].slot) < 0
                || crypt_token_json_set(fresh.cd, recovery, nullptr) < 0)
                return failure;
        }
        Header check{repaired};
        if (!check.load(v) || check.usable != old.usable || check.check(slot, keys.current) != slot || !stillCurrent())
            return failure;
        const auto &after = fido ? check.fido : check.tpm;
        auto expected = old.records;
        if (setup) {
            if (after.size() != 1 || !after.first().dedicated || after.first().pin != bool(*keys.replacement)
                || !old.inactive.contains(QString::number(after.first().slot)) || expected.contains(after.firstKey()))
                return failure;
            const auto record = check.records.value(after.firstKey());
            if (fido ? record["fido2-uv-required"] != false
                     : record["tpm2-pcr-bank"] != "sha256" || record["tpm2-pcrs"].toArray() != (firmware ? QJsonArray{0, 7} : QJsonArray{7}))
                return failure;
            expected.insert(after.firstKey(), record);
            if (activate(check.cd, nullptr, after.firstKey(), keys.replacement, fido ? v.keyDevice : QByteArray()) != after.first().slot)
                return failure;
        } else {
            if (!check.inactive.contains(QString::number(methods[recovery].slot)))
                return failure;
            expected.remove(recovery);
        }
        if (check.records != expected)
            return failure;
        success = true;
        auto message = fido ? (setup ? i18n("Security key and recovery passphrase verified.") : i18n("Security key removed. Recovery passphrase verified."))
                            : (setup ? i18n("TPM unlock and recovery passphrase verified.") : i18n("TPM unlock removed. Recovery passphrase verified."));
        if (startup)
            message += "\n" + i18n("Restart to test startup. Keep your recovery passphrase handy.");
        if (!work.remove())
            message += "\n" + i18n("The change succeeded. Ask an administrator to secure the old header in %1.", work.path());
        return message;
    }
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
