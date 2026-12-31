// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "probe.h"
#include "setup.h"
#include "sleep.h"

#include <KLocalizedString>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QStorageInfo>
#include <QRegularExpression>
#include <tss2/tss2_sys.h>
#include <tss2/tss2_tcti_device.h>
#include <algorithm>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
QString failure(int code)
{
    if (code == EACCES || code == EPERM)
        return i18n("Permission denied");
    if (code == ENOENT)
        return i18n("Unavailable");
    return i18n("Cannot read this source");
}

Reading readFile(const QString &path, bool optional = false)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        int code = errno;
        if (file.error() == QFileDevice::PermissionsError)
            return {{}, i18n("Permission denied")};
        if (optional && code == ENOENT)
            return {};
        return {{}, failure(code)};
    }
    auto data = file.readAll();
    if (file.error() != QFile::NoError)
        return {{}, i18n("Read failed")};
    if (!data.isValidUtf8()) {
        // A replacement character can select a different file. Only tables have independent rows.
        if (path != "/proc/swaps" && path != "/etc/fstab" && path != "/etc/crypttab")
            return {{}, i18n("Unknown format")};
        auto lines = data.split('\n');
        lines.removeIf([](const QByteArray &line) { return !line.isValidUtf8(); });
        return {QString::fromUtf8(lines.join('\n')), i18n("Skipped entries with invalid UTF-8.")};
    }
    // A present but empty kernel command line overrides the fallback. Null means absent.
    return {data.isEmpty() ? QStringLiteral("") : QString::fromUtf8(data.trimmed()), {}};
}

Reading run(const QString &program, const QStringList &args)
{
    QProcess process;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("LC_ALL", "C");
    environment.insert("SYSTEMD_COLORS", "0");
    environment.insert("SYSTEMD_URLIFY", "0");
    process.setProcessEnvironment(environment);
    process.start(program, args, QIODevice::ReadOnly);
    if (!process.waitForStarted())
        return {{}, i18n("Cannot start %1. Check that it is installed.", program)};
    if (!process.waitForFinished(5000)) {
        process.kill();
        process.waitForFinished();
        return {{}, i18n("%1 timed out.", program)};
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        const auto reason = process.readAllStandardError();
        if (reason.contains("Permission denied") || reason.contains("Operation not permitted"))
            return {{}, program == btrfsTool() ? i18n("Permission denied") : i18n("Permission denied for %1", program)};
        return {{}, i18n("%1 failed. Check access and tool support.", program)};
    }
    const auto output = process.readAllStandardOutput();
    if (!output.isValidUtf8())
        return {{}, i18n("Unknown format")};
    return {QString::fromUtf8(output).trimmed(), {}};
}

void swapUnits(Evidence &e)
{
    QSet<QString> persistent, runtime;
    const QStringList roots{"/etc/systemd/system.control", "/run/systemd/system.control", "/run/systemd/transient",
                            "/run/systemd/generator.early", "/etc/systemd/system", "/etc/systemd/system.attached",
                            "/run/systemd/system", "/run/systemd/system.attached", "/run/systemd/generator",
                            "/usr/local/lib/systemd/system", "/usr/lib/systemd/system", "/run/systemd/generator.late"};
    // systemd ignores both drop-ins and dependency links of a masked parent.
    const auto parentMasked = [&roots](const QString &directory) {
        const auto parent = directory.section('.', 0, -2);
        // Type, prefix and template directories also belong to other units.
        const auto stem = parent.section('.', 0, -2);
        const auto at = stem.indexOf('@');
        if (stem.isEmpty() || (at < 0 ? stem.endsWith('-') : at == stem.size() - 1))
            return false;
        // systemd looks for an explicit instance before using its template.
        QStringList names{parent};
        if (at >= 0)
            names << stem.left(at + 1) + parent.mid(stem.size());
        for (const auto &name : std::as_const(names)) {
            for (const auto &root : roots) {
                if (root.startsWith("/run/"))
                    continue;
                const QFileInfo file(root + '/' + name);
                if (file.exists())
                    return file.size() == 0; // Empty file or link to /dev/null.
            }
        }
        return false;
    };
    for (const auto &base : roots) {
        QDir dir(base);
        if (!dir.exists())
            continue;
        if (!dir.isReadable()) {
            e.unitErrors << i18n("Permission denied for %1", base);
            continue;
        }
        // A drop-in can change a generated unit without replacing its .swap file.
        for (const auto &name : dir.entryList({"*.swap.d", "swap.d"}, QDir::Dirs | QDir::CaseSensitive)) {
            const QDir overrides(dir.filePath(name));
            if (!overrides.isReadable() || !overrides.entryList({"*.conf"}, QDir::Files | QDir::System).isEmpty())
                e.unitErrors << i18n("Check swap unit overrides in %1 before changing swap.", overrides.path());
        }
        const bool temporary = base.startsWith("/run/");
        for (const auto &name : dir.entryList({"*.swap"}, QDir::Files | QDir::System | QDir::CaseSensitive)) {
            // An override under /run can hide a vendor unit only until restart.
            if (persistent.contains(name) || (temporary && runtime.contains(name)))
                continue;
            (temporary ? runtime : persistent).insert(name);
            const QString path = dir.filePath(name);
            if (QFileInfo(path).symLinkTarget() == "/dev/null") {
                e.unitErrors << i18n("%1 is masked. Check startup settings.", temporary ? path : name);
                continue;
            }
            if (!QFileInfo(path).isFile())
                continue;
            e.units << Unit{path, readFile(path)};
        }
    }
    // fstab may have changed since the last run of systemd-fstab-generator.
    if (e.units.isEmpty() && std::ranges::all_of(e.fstab.text.split('\n'), [](const QString &line) {
            return swapFields(line).isEmpty();
        }))
        return;
    // Any [Unit] section can request swap directly, without an enablement link.
    QStringList unitFiles, dropinDirs;
    for (const QString type : {"service", "socket", "device", "mount", "automount", "swap", "target", "path", "timer", "slice", "scope"}) {
        unitFiles << "*." + type;
        dropinDirs << "*." + type + ".d" << type + ".d";
    }
    QSet<QString> seen, requests;
    for (const auto &root : roots) {
        if (root.startsWith("/run/"))
            continue;
        const QDir dir(root);
        for (const auto &name : dir.entryList({"*.wants", "*.requires", "*.upholds"}, QDir::Dirs | QDir::CaseSensitive)) {
            const QDir links(dir.filePath(name));
            if (parentMasked(name))
                continue;
            if (!links.isReadable())
                e.unitErrors << i18n("Permission denied for %1", links.path());
            for (const auto &link : links.entryInfoList({"*.swap"}, QDir::Files | QDir::System | QDir::CaseSensitive)) {
                const auto key = name + '/' + link.fileName();
                if (seen.contains(key))
                    continue;
                seen.insert(key);
                if (link.isSymbolicLink() && (!link.exists() || link.size() > 0))
                    requests.insert(link.fileName());
            }
        }
        auto files = dir.entryList(unitFiles, QDir::Files | QDir::System | QDir::CaseSensitive);
        for (const auto &name : dir.entryList(dropinDirs, QDir::Dirs | QDir::CaseSensitive)) {
            if (parentMasked(name))
                continue;
            const QDir dropins(dir.filePath(name));
            if (!dropins.isReadable())
                e.unitErrors << i18n("Permission denied for %1", dropins.path());
            for (const auto &file : dropins.entryList({"*.conf"}, QDir::Files | QDir::System | QDir::CaseSensitive))
                files << name + '/' + file;
        }
        for (const auto &file : std::as_const(files)) {
            if (seen.contains(file))
                continue;
            seen.insert(file);
            const auto path = dir.filePath(file);
            if (!QFileInfo(path).isFile())
                continue;
            auto config = readFile(path);
            if (!config.error.isEmpty()) {
                e.unitErrors << file + " — " + config.error;
                continue;
            }
            if (!config.text.contains(".swap") && !config.text.contains('%'))
                continue;
            const auto owner = file.section('/', 0, 0);
            const bool dropIn = owner.endsWith(".d");
            const auto unit = dropIn ? owner.chopped(2) : owner;
            const auto type = unit.section('.', -1);
            const auto stem = unit.section('.', 0, -2);
            // Type and prefix drop-ins do not identify a single unit.
            const bool shared = dropIn && (stem.isEmpty() || stem.endsWith('-'));
            const auto prefix = stem.section('@', 0, 0);
            static const QRegularExpression comments(R"((?m)^[ \t]*[#;][^\n]*\n?)");
            static const QRegularExpression dependency(R"(^(?:Wants|Requires|BindsTo|Upholds|OnSuccess|OnFailure)\s*=)");
            QString section;
            config.text.replace("\r\n", "\n").remove(comments).replace("\\\n", " ");
            for (const auto &line : config.text.split('\n')) {
                const auto part = line.trimmed();
                if (part.startsWith('['))
                    section = part;
                const bool trigger = (type == "timer" && section == "[Timer]") || (type == "path" && section == "[Path]");
                if ((section == "[Unit]" && dependency.match(part).hasMatch()) || (trigger && part.section('=', 0, 0).trimmed() == "Unit")) {
                    for (auto name : part.section('=', 1).simplified().split(' ')) {
                        // systemd rejects unescaped instances in unit names.
                        if (name.contains("%I"))
                            continue;
                        name.replace("%n", "%N." + type);
                        if (!shared) {
                            name.replace("%p", prefix).replace("%j", prefix.section('-', -1));
                            if (stem != prefix + '@')
                                name.replace("%i", stem.section('@', 1)).replace("%N", stem);
                        }
                        // Only the literal tail after the last specifier is fixed.
                        const auto last = name.lastIndexOf('%');
                        if (name.endsWith(".swap") || (last >= 0 && QStringLiteral(".swap").endsWith(name.mid(last + 2))))
                            requests.insert(name);
                    }
                }
            }
        }
    }
    e.wantedUnits = requests.values();
    e.wantedUnits.sort();
}

void identify(Tpm &device)
{
    size_t size = 0;
    const auto path = QFile::encodeName(device.path);
    if (Tss2_Tcti_Device_Init(nullptr, &size, path.constData()) != TSS2_RC_SUCCESS)
        return;
    QByteArray transport(size, Qt::Uninitialized);
    auto *tcti = reinterpret_cast<TSS2_TCTI_CONTEXT *>(transport.data());
    if (Tss2_Tcti_Device_Init(tcti, &size, path.constData()) != TSS2_RC_SUCCESS)
        return;

    QByteArray context(Tss2_Sys_GetContextSize(0), Qt::Uninitialized);
    auto *sys = reinterpret_cast<TSS2_SYS_CONTEXT *>(context.data());
    TSS2_ABI_VERSION abi = TSS2_ABI_VERSION_CURRENT;
    TPMS_CAPABILITY_DATA data{};
    TPMI_YES_NO more{};
    if (Tss2_Sys_Initialize(sys, context.size(), tcti, &abi) == TSS2_RC_SUCCESS) {
        device.responding = Tss2_Sys_GetCapability(sys, nullptr, TPM2_CAP_TPM_PROPERTIES, TPM2_PT_MANUFACTURER,
            TPM2_PT_FIRMWARE_VERSION_2 - TPM2_PT_MANUFACTURER + 1, &more, &data, nullptr) == TSS2_RC_SUCCESS
            && data.capability == TPM2_CAP_TPM_PROPERTIES && data.data.tpmProperties.count;
        Tss2_Sys_Finalize(sys);
    }
    Tss2_Tcti_Finalize(tcti);
    if (!device.responding)
        return;
    QString high, low;
    const auto &properties = data.data.tpmProperties;
    for (quint32 i = 0; i < properties.count; ++i) {
        const auto [id, value] = properties.tpmProperty[i];
        const auto hex = QStringLiteral("%1").arg(value, 8, 16, QChar('0')).toUpper();
        if (id == TPM2_PT_MANUFACTURER) {
            auto name = QByteArray::fromHex(hex.toLatin1());
            while (name.endsWith('\0'))
                name.chop(1);
            device.manufacturer = QString::fromLatin1(name).trimmed();
            if (!QRegularExpression("^[ -~]+$").match(device.manufacturer).hasMatch())
                device.manufacturer = "0x" + hex;
        } else if (id == TPM2_PT_FIRMWARE_VERSION_1) {
            high = hex;
        } else if (id == TPM2_PT_FIRMWARE_VERSION_2) {
            low = hex;
        }
    }
    if (!high.isEmpty() && !low.isEmpty())
        device.firmware = "0x" + high + low;
}
}

void Probe::readTpms(Evidence &e, const QString &root)
{
    e.tpms.clear();
    e.tpmError.clear();
    QDir dir(root + "/sys/class/tpm");
    if (!dir.exists() || !dir.isReadable() || !QFileInfo(dir.path()).isExecutable()) {
        e.tpmError = dir.exists() ? i18n("Permission denied for %1", dir.path()) : i18n("TPM information is unavailable in sysfs.");
        return;
    }
    for (const auto &name : dir.entryList({"tpm[0-9]*"}, QDir::Dirs)) {
        if (!QRegularExpression("^tpm[0-9]+$").match(name).hasMatch())
            continue;
        const QDir chip(dir.filePath(name));
        Tpm device;
        const QString managed = "/dev/tpmrm" + name.mid(3);
        device.path = QFile::exists(root + managed) ? managed : "/dev/" + name;
        device.version = readFile(chip.filePath("tpm_version_major"));
        device.driver = QFileInfo(QFileInfo(chip.filePath("device/driver")).symLinkTarget()).fileName();
        if (::access(QFile::encodeName(root + device.path), R_OK | W_OK) != 0) {
            device.accessDenied = errno == EACCES || errno == EPERM;
            device.access = failure(errno);
        } else {
            device.access = i18n("Device permissions allow access");
            if (device.version.text == "2" && root.isEmpty())
                identify(device);
            if (device.version.text == "2" && !device.responding)
                device.access = i18n("The TPM check failed. Try refreshing the page.");
        }

        QFile log(root + "/sys/kernel/security/" + name + "/binary_bios_measurements");
        if (!log.open(QIODevice::ReadOnly)) {
            device.logDenied = errno == EACCES || errno == EPERM || log.error() == QFileDevice::PermissionsError;
            device.log.error = device.logDenied ? i18n("Permission denied") : failure(errno);
        } else {
            char byte;
            const auto count = log.read(&byte, 1);
            device.log.text = count == 1 ? i18n("Available") : count == 0 ? i18n("Empty") : i18n("Read failed");
        }

        if (!chip.isReadable() || !QFileInfo(chip.path()).isExecutable()) {
            device.banksDenied = true;
            e.tpms.append(device);
            continue;
        }
        static const QMap<QString, int> sizes{{"sha1", 40}, {"sha256", 64}, {"sha384", 96}, {"sha512", 128}, {"sm3", 64}};
        for (const auto &folder : chip.entryList({"pcr-*"}, QDir::Dirs)) {
            const auto bank = folder.mid(4);
            const QDir registers(chip.filePath(folder));
            auto &values = device.banks[bank];
            if (!registers.isReadable() || !QFileInfo(registers.path()).isExecutable()) {
                values[-1].error = i18n("Permission denied");
                continue;
            }
            for (const auto &entry : registers.entryList(QDir::Files)) {
                bool ok;
                const auto index = entry.toInt(&ok);
                if (!ok || index < 0 || entry != QString::number(index))
                    continue;
                auto value = readFile(registers.filePath(entry));
                if (value.error.isEmpty() && (value.text.size() != sizes.value(bank)
                    || !QRegularExpression("^[a-fA-F0-9]+$").match(value.text).hasMatch()))
                    value = {{}, i18n("Unknown")};
                values[index] = value;
            }
        }
        e.tpms.append(device);
    }
}

void Probe::readBootFlags(Evidence &e, const QString &root)
{
    e.secureBoot = -1;
    e.secureBootDenied = false;
    // efivarfs prefixes each value with four bytes of variable attributes.
    const auto flag = [&](const QString &name) {
        QFile file(root + "/sys/firmware/efi/efivars/" + name + "-8be4df61-93ca-11d2-aa0d-00e098032b8c");
        if (!file.open(QIODevice::ReadOnly)) {
            e.secureBootDenied |= errno == EACCES || errno == EPERM || file.error() == QFileDevice::PermissionsError;
            return -1;
        }
        const auto data = file.read(6);
        return data.size() == 5 && (data[4] == 0 || data[4] == 1) ? int(data[4]) : -1;
    };
    const int secure = flag("SecureBoot");
    const int setup = flag("SetupMode");
    if (secure == 0 || setup == 1)
        e.secureBoot = 0;
    else if (secure == 1 && setup == 0)
        e.secureBoot = 1;
}

QString storageTool(const QString &path)
{
    const auto program = "/usr" + path;
    return QFileInfo(program).isExecutable() ? program : path;
}

QString btrfsTool()
{
    return QFileInfo("/usr/bin/btrfs").isExecutable() ? "/usr/bin/btrfs" : storageTool("/sbin/btrfs");
}

QString btrfsRestorecon()
{
    return QFileInfo::exists("/sys/fs/selinux/enforce") ? storageTool("/sbin/restorecon") : QString();
}

QString btrfsIssue(const QString &path)
{
    QString error;
    const int root = open(QFile::encodeName(path), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    btrfs_ioctl_fs_info_args info{};
    if (root < 0 || ioctl(root, BTRFS_IOC_FS_INFO, &info) != 0)
        error = failure(errno);
    else if (info.num_devices != 1)
        error = i18n("Cannot verify the swap device on a multi-device Btrfs filesystem.");
    if (root >= 0)
        close(root);
    return error;
}

Evidence Probe::activity()
{
    Evidence e;
    e.memory = readFile("/proc/meminfo");
    e.swaps = readFile("/proc/swaps");
    return e;
}

static const QRegularExpression resumeAssignment(R"((?:^|\n)(?!\s*#)[^\n]*\bRESUME\s*=)");

bool Evidence::hasStartupResume() const
{
    const auto device = resume.text.trimmed();
    return (!device.isEmpty() && device != "0:0") || !initResume.text.trimmed().isEmpty() || commandLine.text.contains("resume=");
}

bool Evidence::allowsAutomaticResume() const
{
    // A pending boot change prevents selection without changing the running policy.
    QString issue;
    return automaticResume && initResume.error.isEmpty() && !initResume.text.contains(resumeAssignment)
        && grub.error.isEmpty() && kernelCmdline.error.isEmpty()
        && Sleep::startupOverrides(grub.text, kernelCmdline.text, issue).isEmpty() && issue.isEmpty();
}

Evidence Probe::collect() const
{
    Evidence e = activity();
    // Override lsblk's implicit exclusion of RAM disks, which can be active swap.
    e.blocks = run(storageTool("/bin/lsblk"), {"--json", "--paths", "--bytes", "--tree", "--exclude", "0", "--output",
                                     "NAME,KNAME,TYPE,FSTYPE,UUID,PARTUUID,LABEL,PARTLABEL,MAJ:MIN,MOUNTPOINTS,SIZE,START,PTTYPE"});
    e.fstab = readFile("/etc/fstab");
    e.crypttab = readFile("/etc/crypttab", true);
    e.commandLine = readFile("/proc/cmdline");
    e.grub = readFile("/etc/default/grub", true);
    QString adminGrub = e.grub.text;
    auto appendAt = adminGrub.size();
    const QDir grubDefaults("/etc/default/grub.d");
    if (grubDefaults.exists() && !grubDefaults.isReadable())
        e.grub.error = i18n("Permission denied");
    for (const auto &name : grubDefaults.entryList({"*.cfg"}, QDir::Files | QDir::System | QDir::CaseSensitive, QDir::Name)) {
        const auto path = grubDefaults.filePath(name);
        const auto part = QFileInfo(path).isFile() ? readFile(path) : Reading{{}, i18n("Cannot read this source")};
        if (!part.error.isEmpty())
            e.grub.error = part.error;
        if (path != Sleep::grub) {
            adminGrub += "\n" + part.text;
            if (path < Sleep::grub)
                appendAt = adminGrub.size();
        }
        e.grub.text += "\n" + part.text;
    }
    e.kernelCmdline = readFile("/etc/kernel/cmdline", true);
    e.resume = readFile("/sys/power/resume");
    e.offset = readFile("/sys/power/resume_offset");
    e.states = readFile("/sys/power/state");
    readBootFlags(e);
    e.lockdown = readFile("/sys/kernel/security/lockdown");
    auto managedFile = [&](const QString &path) {
        const auto input = readFile(path, true);
        if (!input.error.isEmpty() || QFileInfo(path).isSymLink())
            e.sleepError = i18n("Cannot verify the managed sleep settings.");
        return input.text;
    };
    e.sleepGrub = managedFile(Sleep::grub);
    e.sleepInit = managedFile(Sleep::init);
    e.sleepPolicy = managedFile(Sleep::policy);
    auto modes = readFile("/sys/power/disk");
    e.sleepModesError = modes.error;
    e.sleepModes = modes.text.remove('[').remove(']').simplified().split(' ', Qt::SkipEmptyParts);
    e.sleepModes = e.sleepModes.filter(QRegularExpression("^(platform|shutdown|reboot|suspend)$"));
    const QDir variables("/sys/firmware/efi/efivars");
    if (!variables.entryList({"StubInfo-*", "LoaderEntrySelected-*"}, QDir::Files).isEmpty()
        || !QFileInfo::exists("/boot/grub/grub.cfg") || !QFileInfo::exists("/etc/default/grub")
        || !QFileInfo("/usr/sbin/mkinitramfs").isExecutable() || !QFileInfo("/usr/sbin/grub-mkconfig").isExecutable()
        || !QFileInfo("/usr/sbin/update-initramfs").isExecutable() || !QFileInfo("/usr/sbin/update-grub").isExecutable()
        || QFileInfo::exists("/usr/bin/dracut") || QFileInfo::exists("/run/systemd/boot-loader-entries") || QFileInfo::exists("/etc/kernel/uki.conf"))
        e.sleepError = i18n("Boot repair requires GRUB and initramfs-tools. Other setups are inspection only.");
    // Mirror mkinitramfs: local files mask vendor files of the same name.
    const QDir local("/etc/initramfs-tools/conf.d");
    static const QRegularExpression namePattern("^[a-zA-Z0-9][a-zA-Z0-9._-]*$");
    auto collectResume = [&](const QString &path, bool optional = false) {
        const auto input = readFile(path, optional);
        if (!input.error.isEmpty())
            e.initResume.error = path + " — " + input.error;
        if (path.endsWith("/resume") || input.text.contains("RESUME"))
            e.initResume.text += "\n" + input.text;
        if (path != Sleep::init && input.text.contains(resumeAssignment))
            e.sleepError = i18n("An administrator sets resume arguments outside this page. Check the boot configuration.");
    };
    collectResume("/etc/initramfs-tools/initramfs.conf", true);
    for (const auto &dir : {QDir("/usr/share/initramfs-tools/conf.d"), local}) {
        if (dir.exists() && !dir.isReadable())
            e.initResume.error = dir.path() + " — " + i18n("Permission denied");
        for (const auto &name : dir.entryList(QDir::Files, QDir::Name)) {
            if (namePattern.match(name).hasMatch() && !name.contains(".dpkg-") && (dir == local || !local.exists(name)))
                collectResume(dir.filePath(name));
        }
    }
    QString grubIssue;
    const bool overrideResume = !Sleep::startupOverrides(adminGrub, e.kernelCmdline.text, grubIssue).isEmpty() || !grubIssue.isEmpty();
    if (!grubIssue.isEmpty())
        e.sleepError = grubIssue;
    else if (overrideResume)
        e.sleepError = i18n("An administrator sets resume arguments outside this page. Check the boot configuration.");
    else if (e.sleepError.isEmpty()) {
        // Try the managed append in load order. A later assignment or an earlier -- can hide it.
        const auto append = Sleep::bootConfig({}, {}, 0);
        adminGrub.insert(appendAt, "\n" + append);
        if (Sleep::grubArguments(adminGrub, grubIssue, append) != QStringList{"noresume"} || !grubIssue.isEmpty())
            e.sleepError = i18n("GRUB would ignore the resume settings. Check the command line and file order in /etc/default/grub.d.");
    }
    if (!e.initResume.error.isEmpty())
        e.sleepError = e.initResume.error;
    e.systemSleep = run("/usr/bin/systemd-analyze", {"cat-config", "--tldr", "systemd/sleep.conf"});
    const auto &config = e.systemSleep;
    // systemd 255+ can store the swap location in EFI just before sleep.
    // An initrd run of systemd alone does not prove it included the resume module.
    struct statfs vars {};
    if (e.resume.text == "0:0" && Sleep::startupArguments(e.commandLine.text).isEmpty()
        && !statfs("/sys/firmware/efi/efivars", &vars)
        && vars.f_type == EFIVARFS_MAGIC && !(vars.f_flags & ST_RDONLY)
        && QFileInfo("/usr/lib/systemd/system-generators/systemd-hibernate-resume-generator").isExecutable()) {
        const auto manager = run("/usr/bin/systemctl", {"show", "-p", "Version", "-p", "InitRDGeneratorsStartTimestampMonotonic"});
        const auto version = QRegularExpression("(?m)^Version=([0-9]+)").match(manager.text).captured(1).toInt();
        e.automaticResume = manager.error.isEmpty() && version >= 255
            && manager.text.contains(QRegularExpression("(?m)^InitRDGeneratorsStartTimestampMonotonic=[1-9][0-9]*$"));
    }
    if (QFileInfo(Sleep::policy).isSymLink() || (QFileInfo::exists(Sleep::policy) && e.sleepPolicy.isNull()))
        e.systemSleep.error = i18n("Cannot verify the managed sleep settings.");
    auto other = config.text;
    const auto managed = Sleep::policyBlock(e);
    if (!e.sleepPolicy.isEmpty() && other.contains(managed))
        other.remove(other.indexOf(managed), managed.size());
    static const QRegularExpression sleepOverride(R"((?:^|\n)\s*(?:AllowHibernation|AllowSuspendThenHibernate|HibernateMode|HibernateDelaySec)\s*=)");
    if (e.sleepError.isEmpty() && (!config.error.isEmpty() || other.contains(sleepOverride)
        || (!e.sleepPolicy.isEmpty() && !config.text.contains(managed))))
        e.sleepError = i18n("Check existing systemd sleep overrides before changing policy.");
    swapUnits(e);
    probeSetup(e);
    readZswap(e);
    for (const auto service : {"zramswap.service", "zram-config.service"}) {
        const auto state = run("/usr/bin/systemctl", {"--root=/", "is-enabled", service}).text;
        if (state == "enabled" || state == "enabled-runtime") {
            e.zramManaged = true;
            break;
        }
    }
    if (!e.zramManaged && QFileInfo::exists("/usr/lib/systemd/system-generators/zram-generator")) {
        const auto config = run("/usr/bin/systemd-analyze", {"cat-config", "systemd/zram-generator.conf"});
        // Expressions can depend on RAM at boot. Leave ambiguous sections to the manager.
        static const QRegularExpression section(R"((?:^|\n)\s*\[zram[0-9]+\])");
        static const QRegularExpression enabled(R"((?:^|\s)systemd\.zram(?:=(?:1|yes|true|on))?(?:\s|$))");
        e.zramManaged = !config.error.isEmpty() || config.text.contains(section) || e.commandLine.text.contains(enabled);
    }
    if (purpose == Display)
        readTpms(e);
    const auto query = QDBusMessage::createMethodCall("org.freedesktop.login1", "/org/freedesktop/login1",
                                                      "org.freedesktop.login1.Manager", "CanHibernate");
    QDBusReply<QString> reply = QDBusConnection::systemBus().call(query, QDBus::Block, 2000);
    if (reply.isValid())
        e.logind.text = reply.value();
    else
        e.logind.error = reply.error().type() == QDBusError::AccessDenied
            ? i18n("Permission denied") : i18n("Cannot contact systemd-logind");
    return e;
}

void Probe::readZswap(Evidence &e)
{
    const auto denied = i18n("Permission denied") + ". " + i18n("Choose Check as Administrator to read protected information.");
    const auto live = readFile(zswapParameter);
    if (live.text != "Y" && live.text != "N") {
        e.compressionError = live.error.isEmpty() ? i18n("Unknown format") : live.error;
        e.zswap.value = -2;
        if (live.error == i18n("Permission denied"))
            e.zswap.error = denied;
        return;
    }
    e.compression = live.text == "Y";
    const QString tool = "/usr/bin/systemd-tmpfiles";
    auto rules = run(tool, {"--tldr", "--no-pager"});
    if (rules.error == i18n("Permission denied for %1", tool))
        rules.error = denied;
    const auto service = run("/usr/bin/systemctl", {"show", "-p", "LoadState,ActiveState,UnitFileState,ExecStart,NeedDaemonReload",
                                                   "systemd-tmpfiles-setup.service"});
    e.zswap = zswapBoot(e.compression, rules, service);
}

int Probe::delayMinutes(const QString &duration)
{
    const auto output = run("/usr/bin/systemd-analyze", {"timespan", "--", duration});
    static const QRegularExpression usec(R"(\n\s*us:\s*([0-9]+)\s*\n)");
    bool ok;
    const auto value = usec.match(output.text).captured(1).toULongLong(&ok);
    constexpr quint64 minute = 60000000;
    return ok && value > 0 && value <= 1440 * minute && value % minute == 0 ? int(value / minute) : 0;
}

Mapping Probe::mapFile(const QString &path) const
{
    // A directory we cannot traverse can hide the actual mount from QStorageInfo.
    const auto name = QFile::encodeName(path);
    struct stat st {};
    if (lstat(name, &st) != 0)
        return {{}, {}, {{}, failure(errno)}};
    if (!S_ISREG(st.st_mode))
        return {{}, {}, {{}, i18n("Not a regular file")}};
    QStorageInfo storage(path);
    Mapping result{QString::fromLocal8Bit(storage.device()), QString::fromLatin1(storage.fileSystemType()), {}, sysconf(_SC_PAGESIZE)};
    if (result.filesystem != "ext4" && result.filesystem != "xfs" && result.filesystem != "btrfs") {
        result.position.error = storage.isValid() ? i18n("Unsupported filesystem") : i18n("Cannot identify the backing filesystem");
        return result;
    }
    if (result.filesystem == "btrfs") {
        // map-swapfile -r gives an offset but does not identify the member holding it.
        result.position.error = btrfsIssue(storage.rootPath());
        if (!result.position.error.isEmpty()) {
            result.device.clear();
            return result;
        }
    }
    if (result.filesystem == "btrfs") {
        result.position = run(btrfsTool(), {"inspect-internal", "map-swapfile", "-r", path});
        return result;
    }
    const int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        result.position.error = failure(errno);
        return result;
    }
    alignas(fiemap) unsigned char buffer[sizeof(fiemap) + sizeof(fiemap_extent)]{};
    auto *map = reinterpret_cast<fiemap *>(buffer);
    // FIEMAP can truncate a one-byte request to one filesystem block, smaller than a page.
    map->fm_length = result.pageSize;
    map->fm_extent_count = 1;
    if (ioctl(fd, FS_IOC_FIEMAP, map) != 0) {
        result.position.error = failure(errno);
    } else {
        const auto &extent = map->fm_extents[0];
        if (!map->fm_mapped_extents || extent.fe_logical != 0 || extent.fe_length < quint64(result.pageSize)
            || (extent.fe_flags & ~(FIEMAP_EXTENT_LAST | FIEMAP_EXTENT_UNWRITTEN)))
            result.position.error = i18n("Cannot verify the first extent");
        else
            result.position.text = QString::number(extent.fe_physical);
    }
    close(fd);
    return result;
}
