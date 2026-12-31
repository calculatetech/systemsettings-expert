// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "sleep.h"

#include <KLocalizedString>
#include <QDir>
#include <QFileInfo>
#include <QLocale>
#include <QRegularExpression>
#include <QStringDecoder>
#include <algorithm>

namespace {
struct Section {
    QString title, icon;
    QVariantList rows, details;

    void add(const QString &label, const QString &value)
    {
        rows << QVariantMap{{"label", label}, {"value", value}};
    }

    void detail(const QString &label, const QString &value)
    {
        details << QVariantMap{{"label", label}, {"value", value}};
    }

    QVariant render() const
    {
        QVariantMap section{{"title", title}, {"icon", icon}, {"rows", rows}};
        if (!details.isEmpty())
            section.insert("details", details);
        return section;
    }
};

QString unknown()
{
    return i18n("Unknown");
}

QString sizeText(qint64 bytes)
{
    return bytes < 0 ? unknown() : QLocale().formattedDataSize(bytes);
}

QString reading(const Reading &r)
{
    if (!r.error.isEmpty())
        return r.error;
    return r.text.isEmpty() ? unknown() : r.text;
}

void issues(QVariantList &page, QStringList messages)
{
    messages.removeDuplicates();
    if (!messages.isEmpty()) {
        Section section{i18n("Incomplete information"), "dialog-warning"};
        for (const auto &message : messages)
            section.add({}, message);
        page << section.render();
    }
}

bool anyBacking(const Device *device, const Snapshot &s, auto matches)
{
    QList<const Device *> devices{device};
    for (qsizetype i = 0; i < devices.size(); ++i) {
        const auto *current = devices.at(i);
        if (matches(current))
            return true;
        if (!current)
            continue;
        for (const auto &path : current->parents) {
            const auto *parent = s.resolve(path);
            if (!devices.contains(parent))
                devices << parent;
        }
    }
    return false;
}

bool onZram(const Swap &a, const Snapshot &s)
{
    return a.zram || a.backing.startsWith("/dev/zram") || anyBacking(a.device, s, [](const Device *d) {
        return d && (d->path.startsWith("/dev/zram") || d->kernel.startsWith("/dev/zram"));
    });
}

bool onRamDisk(const Swap &a, const Snapshot &s)
{
    if (!a.device) {
        static const QRegularExpression ramDisk("^/dev/ram[0-9]+$");
        return ramDisk.match(a.file ? a.backing : a.path).hasMatch();
    }
    // Linux reserves block major 1 for RAM disks.
    return anyBacking(a.device, s, [](const Device *d) { return d && d->number.startsWith("1:"); });
}

bool encryptedContainer(const Device &d)
{
    return d.fs == "crypto_LUKS" || d.fs == "BitLocker" || d.fs == "cs_fvault2";
}

bool uncertainBacking(const Device *d, const Snapshot &s)
{
    // An intermediate volume can itself have mixed backing devices.
    return anyBacking(d, s, [](const Device *p) { return !p || p->type.isEmpty() || p->encrypted || encryptedContainer(*p); });
}

QString encryption(const Device *d, const Snapshot &s)
{
    if (!d)
        return unknown();
    if (encryptedContainer(*d))
        return d->fs == "crypto_LUKS" ? i18n("LUKS container") : i18n("Encrypted container");
    if (!d->encrypted && uncertainBacking(d, s))
        return unknown();
    if (d->ephemeral)
        return *d->ephemeral;
    if (d->encrypted && d->allKeysPersistent)
        return i18n("LUKS mapping, persistent key configured. Early unlock status is unknown.");
    if (d->encrypted)
        return i18n("Encrypted mapping, key lifetime unknown");
    if (d->fs.isEmpty())
        return unknown();
    return i18n("No encryption detected");
}

QString kind(const Swap &a)
{
    if (a.zram)
        return i18n("Compressed RAM (zram)");
    if (a.file)
        return i18n("Swap file");
    if (!a.device)
        return i18n("Block device not identified");
    if (a.device->type == "lvm")
        return i18n("Logical volume");
    if (a.device->type == "part")
        return i18n("Partition");
    return a.device->type.isEmpty() ? unknown() : a.device->type;
}

enum class Syntax { Kernel, Generator, Display, Assignment };

bool argumentSpace(QChar c, Syntax syntax)
{
    return (c.unicode() < 128 && c.isSpace()) || (syntax == Syntax::Kernel && c.unicode() == 0xa0);
}

struct ShellLine {
    inline static const QRegularExpression declaration{"^(export[ \t]+|[a-zA-Z_][a-zA-Z0-9_]*=)"};
    QChar quote;
    QString fragment;
    bool inWord = false;
    bool continued = false;
    bool command = false;
};

QStringList words(const QString &input, Syntax syntax, QString *shellPrefix = nullptr, ShellLine *shell = nullptr)
{
    // Kernel isspace() tests individual bytes, including 0xa0. Keep one character per byte until the split.
    const bool kernel = syntax == Syntax::Kernel;
    const auto line = kernel ? QString::fromLatin1(input.toUtf8()) : input;
    QStringList result;
    qsizetype commandStart = 0;
    QString word;
    if (shell)
        word.swap(shell->fragment);
    QChar quote = shell ? shell->quote : QChar{};
    bool escapedNewline = false;
    for (qsizetype i = 0; i < line.size(); ++i) {
        const QChar c = line.at(i);
        const bool separator = shell && quote.isNull() && QStringLiteral(";&|<>()").contains(c);
        const bool space = separator || argumentSpace(c, syntax);
        const bool singleQuote = c == '\'' && (syntax == Syntax::Assignment || syntax == Syntax::Generator
            || (syntax == Syntax::Display && (word.isEmpty() || word.endsWith('='))));
        if (syntax == Syntax::Assignment && quote.isNull()) {
            if (c == '#' && (shell ? !shell->inWord : word.isEmpty()))
                break;
            if (shell && shell->inWord && c == '$') {
                // A simple $(...) runs in a subshell. Keep it literal so the value itself still counts as dynamic.
                static const QRegularExpression substitution(R"re(^\$\((?:[^()'"\\#`]|'[^']*'|"[^"()\\`]*")*\))re");
                const auto match = substitution.matchView(QStringView(line).sliced(i));
                if (match.hasMatch()) {
                    word += match.capturedView();
                    i += match.capturedLength() - 1;
                    continue;
                }
            }
            if (c == ';' && (shell || shellPrefix)) {
                const auto tail = QStringView(line).sliced(i + 1).trimmed();
                if (tail.isEmpty() || tail.startsWith('#'))
                    break;
                if (shell)
                    shell->command |= !ShellLine::declaration.matchView(tail).hasMatch();
            } else if (separator && shell->continued) {
                shell->command = true;
            }
            if (!shell && QStringLiteral(";&|<>").contains(c)) {
                // Do not expose the next command as part of a literal assignment.
                if (shellPrefix)
                    return {};
                break;
            }
        }
        if (c == '\\' && i + 1 == line.size()) {
            escapedNewline = true;
            if (shell)
                break;
            if (shellPrefix && result.isEmpty())
                return {};
        }
        if (shell) {
            // An assignment can prefix a command, including a return from a sourced file.
            if (!shell->command && !shell->inWord && !space) {
                const bool afterAssignment = commandStart < result.size() && result.at(commandStart).contains('=')
                    && !result.last().isEmpty();
                if (shell->continued || afterAssignment)
                    shell->command = !ShellLine::declaration.matchView(QStringView(line).sliced(i)).hasMatch();
            }
            shell->inWord = !quote.isNull() || !space;
        }
        if (kernel && c == '"')
            word += c;
        if (syntax == Syntax::Assignment && c == '\\' && i + 1 < line.size()
            && (quote.isNull() || ((quote == '"' || quote == '`') && QStringLiteral("\"\\$`").contains(line.at(i + 1))))) {
            word += line.at(++i);
        } else if (c == quote) {
            quote = {};
        } else if (quote.isNull() && (c == '"' || singleQuote || (shell && c == '`'))) {
            quote = c;
        } else if (!quote.isNull() || !space) {
            if (shellPrefix && shellPrefix->isEmpty() && result.isEmpty() && quote != '\'') {
                const auto next = i + 1 < line.size() ? line.at(i + 1) : QChar();
                if (c == '`' || (c == '$' && (next.isLetterOrNumber() || QStringLiteral("_({[@*#?$!-").contains(next))))
                    *shellPrefix = word.section('=', 1) + c;
            }
            word += c;
        } else if (!word.isEmpty()) {
            result << word;
            word.clear();
        }
        if (separator) {
            if (c == '<' || c == '>') {
                result << QStringLiteral(""); // The next word is a redirection target.
            } else {
                result << QString(); // Only a command boundary ends an unset.
                commandStart = result.size();
            }
        }
    }
    if (shell) {
        shell->quote = quote;
        shell->continued = escapedNewline || !quote.isNull();
        shell->inWord &= shell->continued;
        if (shell->continued)
            word.swap(shell->fragment);
    }
    if (kernel && !quote.isNull() && word.startsWith('"'))
        word.remove(0, 1);
    if ((quote.isNull() || syntax == Syntax::Generator) && !word.isEmpty())
        result << word;
    else if (kernel && (word.startsWith("noresume") || word.startsWith("nohibernate") || word.startsWith("hibernate=")))
        // Linux still reads these flags. resumeArguments keeps only the recognized flag.
        result << word;
    else if (!quote.isNull() && (word.startsWith("resume=") || word.startsWith("resume_offset=") || word.startsWith("resume-offset=")
                                 || word.startsWith("noresume=") || word.startsWith("nohibernate=")))
        // An empty value signals invalid evidence without exposing the unfinished argument.
        result << word.left(word.indexOf('=') + 1);
    if (kernel) {
        for (auto &arg : result) {
            // Linux next_arg strips enclosing quotes only at the start of the argument or its value.
            const bool outer = arg.startsWith('"');
            if (outer)
                arg.remove(0, 1);
            const auto value = arg.indexOf('=') + 1;
            const bool quotedValue = value > 0 && value < arg.size() && arg.at(value) == '"';
            if (quotedValue)
                arg.remove(value, 1);
            if ((outer || quotedValue) && arg.endsWith('"'))
                arg.chop(1);
            QStringDecoder decode(QStringDecoder::Utf8, QStringDecoder::Flag::ConvertInitialBom | QStringDecoder::Flag::Stateless);
            arg = decode(arg.toLatin1());
            if (decode.hasError() && arg.startsWith("resume="))
                arg = "resume=";
        }
    }
    return result;
}

QString lastAssignment(const QString &text, const QString &key, bool &uncertain)
{
    bool possibleUnset = false;
    const auto name = key.chopped(1);
    ShellLine shell;
    QString result;
    for (const auto &line : text.split('\n')) {
        auto entry = line.trimmed();
        const bool continued = shell.continued;
        if (!continued) {
            possibleUnset = false;
            if (entry.isEmpty() || entry.startsWith('#'))
                continue;
            shell.command |= !ShellLine::declaration.match(entry).hasMatch();
        }
        // A continuation affects only this logical line. A shell command can affect later lines.
        const auto operands = words(line, Syntax::Assignment, nullptr, &shell);
        for (const auto &operand : operands) {
            if (operand.isNull() || operand == "-f")
                possibleUnset = false;
            else if (operand == "unset")
                possibleUnset = true;
            else if (possibleUnset && operand == name) {
                uncertain = true;
                return {};
            }
        }
        if (entry.startsWith("export ") || entry.startsWith("export\t"))
            entry = entry.mid(6).trimmed();
        if (!entry.startsWith(key) && !shell.fragment.startsWith(key)
            && std::ranges::none_of(operands, [&](const QString &word) { return word.startsWith(key); }))
            continue;
        if (shell.command || continued || shell.continued) {
            uncertain = true;
            return {};
        }
        // Preserve the whole line so compound assignments remain unknown until replaced.
        result = entry;
    }
    return result;
}

bool disablesResume(const QString &arg)
{
    return arg == "noresume" || arg == "nohibernate" || arg == "hibernate=no" || arg == "hibernate=noresume";
}

// Only display resume parameters. Boot arguments can contain credentials.
QStringList resumeArguments(const QStringList &args)
{
    QStringList result;
    for (auto word : args) {
        if (word == "--")
            break;
        // Linux treats dashes as underscores in keys and ignores the suffix of these two flags.
        if (word.startsWith("resume-offset="))
            word[6] = '_';
        else if (word.startsWith("noresume"))
            word = "noresume";
        else if (word.startsWith("nohibernate"))
            word = "nohibernate";
        else if (word.startsWith("hibernate=noresume"))
            word = "hibernate=noresume";
        else if (word.startsWith("hibernate=no") && !word.startsWith("hibernate=nocompress"))
            word = "hibernate=no";
        if (disablesResume(word) || word.startsWith("resume=") || word.startsWith("resume_offset="))
            result << word;
    }
    result.removeDuplicates();
    return result;
}

QStringList visibleArguments(const QString &line, QStringList args, const Snapshot &s)
{
    const auto first = line.indexOf('\'');
    if (first < 0)
        return args;
    // Linux ignores single quotes. A credential can contain what looks like a resume argument.
    const auto last = line.lastIndexOf('\'');
    static const QRegularExpression complete(R"((?:^|[\s=])'[^']*'(?=\s|$))");
    const bool ambiguous = QString(line).remove(complete).contains('\'');
    // Don't guess which apostrophes delimit a value. Remove the whole ambiguous span before parsing.
    auto redacted = line;
    if (ambiguous)
        redacted.replace(first, last - first + 1, "''");
    const auto outside = resumeArguments(words(redacted, Syntax::Display));
    // Any ambiguous quote can open an unfinished credential, even after a literal prefix.
    const auto safe = ambiguous ? resumeArguments(words(line.left(first), Syntax::Display)) : outside;
    args.removeIf([&](const QString &arg) {
        if (disablesResume(arg) || safe.contains(arg))
            return false;
        if (!ambiguous)
            return true;
        // Only repeat values independently reported by the inventory.
        if (arg.startsWith("resume=/dev/") && s.swaps.contains(arg.mid(7)))
            return false;
        if (!outside.contains(arg))
            return true;
        if (arg.startsWith("resume="))
            return !std::ranges::any_of(s.devices, [&](const Device &d) { return d.matches(arg.mid(7)); });
        return s.evidence.offset.text.isEmpty() || arg != "resume_offset=" + s.evidence.offset.text;
    });
    return args;
}

QStringList values(const QStringList &arguments, const QString &key)
{
    QStringList result;
    for (const auto &word : arguments)
        if (word.startsWith(key + '='))
            result << word.mid(key.size() + 1);
    return result;
}

bool number(const QString &text)
{
    bool ok;
    text.toULongLong(&ok);
    return ok && !text.startsWith('-');
}

Section resumeStatus(Snapshot &s, bool administrator, const Swap *&selected)
{
    const auto &e = s.evidence;
    Section status{i18n("Resume target"), "system-suspend-hibernate"};
    const auto arguments = Sleep::kernelArguments(e.commandLine.text);
    const auto shown = visibleArguments(e.commandLine.text, arguments, s);
    const auto cmd = values(arguments, "resume");
    const auto offsets = values(arguments, "resume_offset");
    const bool disabled = std::ranges::any_of(arguments, disablesResume);
    bool dynamicResume = false;
    const auto configured = lastAssignment(e.initResume.text, "RESUME=", dynamicResume);
    QString initPrefix;
    const auto parsedInit = words(configured, Syntax::Assignment, &initPrefix);
    dynamicResume |= !initPrefix.isEmpty() || parsedInit.size() > 1;
    const auto init = dynamicResume ? QString() : parsedInit.value(0).mid(7);
    const auto argument = cmd.value(0);
    const bool hiddenTarget = !argument.isEmpty() && !shown.contains("resume=" + argument);
    static const QRegularExpression deviceNumber("^[0-9]+:[0-9]+$");
    const bool kernelDeviceKnown = e.resume.error.isEmpty() && deviceNumber.match(e.resume.text).hasMatch();
    const bool live = kernelDeviceKnown && e.resume.text != "0:0";
    QString target = argument;
    if (target.isEmpty() && init != "none" && init != "auto")
        target = init;
    if (target.isEmpty() && live)
        target = e.resume.text;
    const auto *device = s.resolve(target);
    const bool kernelOffsetKnown = e.offset.error.isEmpty() && number(e.offset.text);
    const bool missingOffset = offsets.isEmpty() && argument.isEmpty() && live && !kernelOffsetKnown;
    const QString offset = offsets.value(0, argument.isEmpty() && live ? e.offset.text : "0");

    status.detail(i18n("Kernel arguments"), !e.commandLine.error.isEmpty() ? e.commandLine.error
               : arguments.isEmpty() ? i18n("No resume arguments") : shown.isEmpty() ? i18n("Hidden") : shown.join(' '));
    status.detail(i18n("initramfs-tools"), !e.initResume.error.isEmpty() ? e.initResume.error
               : dynamicResume ? unknown()
               : configured.isEmpty() ? i18n("No explicit RESUME in conf.d/resume") : init);
    status.detail(i18n("Kernel device"), reading(e.resume));
    status.detail(i18n("Kernel offset (pages)"), reading(e.offset));

    bool conflict = cmd.size() > 1 || offsets.size() > 1 || cmd.contains("") || (!missingOffset && !number(offset))
        || (!configured.isEmpty() && !dynamicResume && init.isEmpty());
    auto lines = e.kernelCmdline.text.split('\n');
    lines.removeIf([](const QString &line) { return line.trimmed().startsWith('#'); });
    const auto kernelLine = lines.join(' ').replace(QRegularExpression("[ \t]+"), " ");
    std::optional<quint64> configuredOffset;
    auto checkBootSource = [&](const QString &name, const Reading &input, const QStringList &args, bool complete, bool fullLine = false) {
        if (!input.error.isEmpty()) {
            status.add(name, input.error);
            return;
        }
        if (args.isEmpty() && !fullLine)
            return;
        const auto visible = fullLine ? visibleArguments(kernelLine, args, s) : args;
        status.detail(name, args.isEmpty() ? i18n("No resume arguments") : visible.isEmpty() ? i18n("Hidden") : visible.join(' '));
        const auto devices = values(args, "resume");
        const auto positions = values(args, "resume_offset");
        conflict |= devices.contains("") || (target.isEmpty() && !positions.isEmpty());
        bool differs = std::ranges::any_of(args, disablesResume) ? !disabled : complete && disabled;
        differs |= fullLine && !cmd.isEmpty() && devices.isEmpty();
        for (const auto &value : devices)
            differs |= value != target && (!device || s.resolve(value) != device);
        if (!missingOffset && complete && (!devices.isEmpty() || (fullLine && !offsets.isEmpty())) && positions.isEmpty())
            differs |= offset.toULongLong() != 0;
        for (const auto &value : positions) {
            const auto pages = value.toULongLong();
            if (missingOffset) {
                conflict |= !number(value) || (configuredOffset && *configuredOffset != pages);
                configuredOffset = pages;
            } else {
                differs |= !number(value) || pages != offset.toULongLong();
            }
        }
        if (differs) {
            status.add(i18n("Warning"), i18n("%1 differs from the current resume settings. Check which boot entry is in use.", name));
            conflict = true;
        }
    };
    QString grubIssue;
    const auto managed = !e.sleepGrub.isEmpty() && Sleep::settings(e)["error"].toString().isEmpty() ? e.sleepGrub : QString();
    const auto grubArgs = Sleep::grubArguments(e.grub.text, grubIssue, managed);
    if (!grubIssue.isEmpty())
        status.add("/etc/default/grub", grubIssue);
    checkBootSource("/etc/default/grub", e.grub, grubArgs, grubIssue.isEmpty());
    checkBootSource("/etc/kernel/cmdline", e.kernelCmdline, Sleep::kernelArguments(kernelLine),
                    true, !e.kernelCmdline.text.isNull());
    if (!argument.isEmpty() && !init.isEmpty() && init != "auto" && init != argument
        && (!device || device != s.resolve(init))) {
        status.add(i18n("Warning"), i18n("The kernel arguments and initramfs-tools specify different resume targets."));
        conflict = true;
    }
    const bool offsetConflict = !target.isEmpty() && kernelDeviceKnown && kernelOffsetKnown
        && (live || e.offset.text.toULongLong() != 0) && offset.toULongLong() != e.offset.text.toULongLong();
    if (offsetConflict || (live && (init == "none" || device != s.resolve(e.resume.text)))) {
        status.add(i18n("Warning"), i18n("The running kernel and configured resume settings differ."));
        conflict = true;
    }
    if (disabled || argument == "none" || (argument.isEmpty() && init == "none" && !live)) {
        status.add(i18n("Disabled"), i18n("Review the boot arguments and initramfs resume settings before using hibernation."));
        return status;
    }
    if (conflict) {
        status.add(i18n("Warning"), i18n("Resolve conflicting or invalid resume settings before choosing an offset."));
        return status;
    }
    const bool missingSource = !kernelDeviceKnown || !e.commandLine.error.isEmpty() || !e.initResume.error.isEmpty() || dynamicResume
        || !e.grub.error.isEmpty() || !grubIssue.isEmpty() || !e.kernelCmdline.error.isEmpty();
    if (target.isEmpty()) {
        const bool automatic = e.allowsAutomaticResume();
        if (!offsets.isEmpty() || (automatic && kernelOffsetKnown && e.offset.text != "0"))
            status.add(unknown(), i18n("A resume offset needs a device. Check the boot arguments and initramfs settings."));
        else if (missingSource || (automatic && !kernelOffsetKnown))
            status.add(unknown(), i18n("Check device identity, configuration access and the physical mapping."));
        else if (automatic)
            status.add(i18n("Selection"), i18n("Automatic (systemd and EFI)"));
        else
            status.add(i18n("Selection"), i18n("No static target detected. Check automatic resume support in the boot environment."));
        return status;
    }
    QList<Swap *> candidates, exact;
    bool unknownFile = false;
    for (auto &a : s.swaps) {
        unknownFile |= a.active && a.file && !a.device;
        if ((device && device == a.device) || a.path == target || a.backing == target) {
            a.role = i18n("Configured device");
            if (a.active) {
                candidates << &a;
                if (!missingOffset && a.pages && *a.pages == offset.toULongLong())
                    exact << &a;
            }
        }
    }
    if (!s.activityKnown) {
        status.add(unknown(), i18n("Cannot compare the target with active swap. Check /proc/swaps."));
        return status;
    }
    if (candidates.isEmpty() && (hiddenTarget || std::ranges::any_of(s.swaps, [](const Swap &a) { return a.active && !a.device; }))) {
        status.add(unknown(), i18n("Check device identity, configuration access and the physical mapping."));
        return status;
    }
    if (!device && candidates.isEmpty()) {
        status.add(unknown(), i18n("Cannot identify %1. Check the device identifier and block device information.", target));
        return status;
    }
    if (candidates.isEmpty()) {
        status.add(i18n("Warning"), i18n("No active swap matches %1. Check the device identifier and activation.", target));
        return status;
    }
    if (exact.size() != 1 && candidates.size() > 1) {
        status.add(i18n("Warning"), i18n("Several swap areas share this device. Verify the intended file and its physical offset."));
        return status;
    }
    auto &a = *(exact.isEmpty() ? candidates.first() : exact.first());
    selected = &a;
    status.add(i18n("Swap area"), a.path);
    if (s.volatileSwap(a)) {
        a.role = i18n("Blocked");
        status.add(a.role, i18n("This swap area cannot reliably retain a readable image across a restart."));
    } else if (!administrator && a.file && !a.pages && a.mapError == i18n("Permission denied")) {
        a.role = unknown();
        status.add(i18n("Permission denied"), i18n("Choose Check as Administrator to verify the swap file location."));
    } else if (!a.pages || !device || (exact.isEmpty() && unknownFile)
               || missingSource || !kernelOffsetKnown || !s.storageIssues.isEmpty()) {
        a.role = unknown();
        status.add(a.role, !a.pages && a.file && !a.mapError.isEmpty()
            ? i18n("The kernel reports the resume settings. The file location could not be checked (%1).", a.mapError)
            : i18n("Check device identity, configuration access and the physical mapping."));
    } else if (exact.isEmpty()) {
        a.role = i18n("Offset mismatch");
        const bool hiddenOffset = !offsets.isEmpty() && !shown.contains("resume_offset=" + offset);
        status.add(a.role, i18n("Configured offset %1, current offset %2 (kernel pages).",
                               hiddenOffset ? i18n("Hidden") : offset, QString::number(*a.pages)));
        // The kernel cannot escape a literal double quote in a parameter.
        const auto spec = hiddenTarget || target == device->number || target.contains('"') ? device->path : target;
        const bool quote = std::ranges::any_of(spec.toUtf8(), [](char c) { return argumentSpace(QChar::fromLatin1(c), Syntax::Kernel); });
        QString preview = "resume=" + (quote ? '"' + spec + '"' : spec);
        if (a.file)
            preview += " resume_offset=" + QString::number(*a.pages);
        status.detail(i18n("Correction preview"), preview);
        status.add({}, i18n("Review the boot parameters and initramfs with an administrator. This preview changes nothing."));
    } else {
        a.role = i18n("Target matches");
        status.add(a.role, i18n("The device and offset agree. Actual resume is untested."));
    }
    return status;
}

void swapPages(Pages &pages, Snapshot &s, bool administrator)
{
    auto &vm = pages["virtualmemory"];
    auto &hib = pages["hibernation"];
    const auto &e = s.evidence;
    Section memory{i18n("Memory overview"), "memory"};
    memory.add(i18n("Physical memory"), sizeText(s.memory.value("MemTotal", -1)));
    memory.add(i18n("Available memory"), sizeText(s.memory.value("MemAvailable", -1)));
    const auto total = s.memory.value("SwapTotal", -1);
    const auto free = s.memory.value("SwapFree", -1);
    memory.add(i18n("Total swap"), sizeText(total));
    memory.add(i18n("Used swap"), sizeText(free >= 0 && free <= total ? total - free : -1));
    vm << memory.render();
    const Swap *selected = nullptr;
    auto resume = resumeStatus(s, administrator, selected);
    const auto gaps = s.storageIssues + s.swapIssues;
    auto memoryGaps = gaps;
    if (!e.memory.error.isEmpty())
        memoryGaps << "/proc/meminfo — " + e.memory.error;
    else if (s.memory.value("MemTotal", -1) < 0 || s.memory.value("MemAvailable", -1) < 0
             || total < 0 || free < 0 || free > total)
        memoryGaps << i18n("Incomplete memory figures in /proc/meminfo.");
    issues(vm, memoryGaps);
    issues(hib, gaps);

    Section sleep{i18n("Hibernation support"), "preferences-system-power-management"};
    bool active = false, persistent = false, unresolved = false;
    for (const auto &a : s.swaps) {
        if (!a.active)
            continue;
        active = true;
        if (s.volatileSwap(a) || s.loopBacked(a.device, a.backing.isEmpty() ? a.path : a.backing))
            continue;
        if (anyBacking(a.device, s, [](const Device *d) { return !d || d->type.isEmpty() || !d->allKeysPersistent; }))
            unresolved = true;
        else
            persistent = true;
    }
    const auto support = Sleep::diskSupport(e);
    const bool noDisk = !persistent && !unresolved && s.activityKnown;
    const auto &answer = e.logind.text;
    QString availability = unknown();
    if (support == false || noDisk || answer == "no" || answer == "na" || answer.contains("inhibit"))
        availability = i18n("Unavailable");
    else if (const auto denied = i18n("Permission denied"); e.logind.error == denied || e.states.error == denied
             || e.sleepModesError == denied || (!persistent && e.swaps.error == denied))
        availability = denied;
    else if (support == true && persistent && e.logind.error.isEmpty()) {
        if (answer == "yes")
            availability = i18n("Available");
        else if (answer == "challenge")
            availability = i18n("Available with authorization");
    }
    sleep.add(administrator ? i18n("Availability as administrator") : i18n("Availability"), availability);
    sleep.add(i18n("Secure Boot"), e.secureBoot < 0 ? (e.secureBootDenied ? i18n("Permission denied") : unknown())
                                                  : e.secureBoot ? i18n("Enabled") : i18n("Disabled"));
    const auto mode = e.lockdown.text.section('[', 1, 1).section(']', 0, 0);
    sleep.add(i18n("Kernel lockdown"), !e.lockdown.error.isEmpty() ? e.lockdown.error
        : mode == "none" ? i18n("Disabled") : mode == "integrity" || mode == "confidentiality" ? mode : unknown());
    sleep.detail(i18n("Kernel sleep states"), reading(e.states));
    if (!e.states.text.isEmpty() && !e.states.text.simplified().split(' ').contains("disk"))
        sleep.detail(i18n("Unsupported"), i18n("The kernel does not list disk sleep."));
    else if ((mode == "integrity" || mode == "confidentiality") && support == true)
        sleep.add({}, i18n("This kernel offers hibernation with lockdown active. Check how it protects the saved memory image."));
    sleep.detail(administrator ? i18n("logind CanHibernate (administrator)") : i18n("logind CanHibernate"), reading(e.logind));
    if (e.logind.text == "challenge")
        sleep.detail({}, i18n("Hibernation requires authorization."));
    else if (e.logind.text.contains("inhibit"))
        sleep.add({}, i18n("An application is blocking hibernation. Close it and refresh."));
    else if (e.logind.text == "no" || e.logind.text == "na")
        sleep.detail({}, i18n("logind does not offer hibernation. Check sleep policy, permissions and kernel support."));
    if (!active && s.activityKnown)
        vm << Section{i18n("No active swap"), "dialog-information"}.render();
    if (noDisk)
        sleep.add(i18n("Blocked"), i18n("Use persistent swap on disk. The same data and any required unlock key must survive a restart."));
    sleep.detail({}, i18n("A hibernation image must fit in one swap area. Capacity alone cannot confirm that resume works."));
    hib << sleep.render();
    for (const auto &a : s.swaps) {
        // A possible block alias makes both the configured entry's activity and the active area's owner uncertain.
        const bool possibleAlias = !a.file && std::ranges::any_of(s.swaps, [&](const Swap &other) {
            if (a.active == other.active || other.file)
                return false;
            const auto &configured = a.active ? other : a;
            if (configured.device)
                return false;
            const auto *d = a.active ? a.device : other.device;
            const auto &id = configured.path;
            return !d || d->matches(id)
                || (d->uuid.isEmpty() && (id.startsWith("UUID=") || id.startsWith("/dev/disk/by-uuid/")))
                || (d->partUuid.isEmpty() && (id.startsWith("PARTUUID=") || id.startsWith("/dev/disk/by-partuuid/")))
                || (d->label.isEmpty() && (id.startsWith("LABEL=") || id.startsWith("/dev/disk/by-label/")))
                || (d->partLabel.isEmpty() && (id.startsWith("PARTLABEL=") || id.startsWith("/dev/disk/by-partlabel/")));
        });
        const bool uncertain = a.file ? !a.mapError.isEmpty() : possibleAlias;
        const bool hidden = s.loopBacked(a.device, a.backing.isEmpty() ? a.path : a.backing);
        Section area{hidden ? i18n("Other swap") : a.path, a.zram ? "memory" : "drive-harddisk"};
        if (!hidden)
            area.add(i18n("Type"), kind(a));
        area.add(i18n("Activity"), a.active ? i18n("Active") : s.activityKnown && !uncertain
                     ? i18n("Inactive") : unknown());
        if (hidden) {
            if (a.active)
                area.add(i18n("Current priority"), a.priority);
            if (!a.configuration.isEmpty())
                area.add(i18n("Configuration"), a.configuration.join("\n"));
            vm << area.render();
            continue;
        }
        if (a.device) {
            area.detail(i18n("Device"), a.device->path);
            area.detail(i18n("Identifier"), a.device->id());
        } else if (!a.backing.isEmpty()) {
            area.detail(i18n("Device"), a.backing);
        } else if (!a.file) {
            area.add(i18n("Warning"), i18n("Device missing or unavailable. Check the disk and its identifier."));
        }
        if (a.file)
            area.detail(i18n("Filesystem"), a.filesystem.isEmpty() ? unknown() : a.filesystem);
        if (!a.active && !a.file && a.device)
            area.add(i18n("Device capacity"), sizeText(a.device->bytes));
        else
            area.add(i18n("Capacity"), sizeText(a.size));
        if (a.active)
            area.add(i18n("Used"), sizeText(a.used));
        if (!a.zram)
            area.detail(i18n("Encryption"), encryption(a.device, s));
        if (a.file && a.active)
            area.detail(i18n("Physical offset (pages)"), a.pages ? QString::number(*a.pages) : a.mapError);
        const bool zram = onZram(a, s);
        const bool volatileStorage = zram || onRamDisk(a, s);
        area.detail(i18n("Resume role"), volatileStorage || (a.device && a.device->ephemeral) ? i18n("Blocked")
                 : a.role.isEmpty() ? i18n("No confirmed selection") : a.role);
        Section other = area;
        auto &detail = selected == &a ? resume : other;
        if (selected == &a)
            resume.details += area.rows + area.details;
        if (a.active)
            area.detail(i18n("Current priority"), a.priority);
        area.detail(i18n("Configuration"), !a.configuration.isEmpty() ? a.configuration.join("\n")
                 : a.zram ? i18n("Dynamic zram, manager unknown")
                 : possibleAlias || !s.swapIssues.isEmpty() ? unknown() : i18n("No startup entry detected"));
        vm << area.render();
        if (zram)
            detail.add({}, i18n("zram works as swap while powered on. It cannot store a hibernation image."));
        else if (volatileStorage)
            detail.add({}, i18n("A RAM disk loses its contents when the computer restarts."));
        else if (a.device && a.device->ephemeral)
            detail.add({}, i18n("Use a persistent encrypted mapping for hibernation."));
        else if (a.device && !a.device->type.isEmpty() && !a.device->encrypted && !encryptedContainer(*a.device) && !a.device->fs.isEmpty())
            detail.add({}, uncertainBacking(a.device, s)
                       ? i18n("Some backing devices may be unencrypted. Check them before hibernating.")
                       : i18n("Plaintext swap can expose memory contents. Check encryption before hibernating."));
        if (selected != &a)
            hib << detail.render();
    }
    hib.prepend(resume.render());
}

QVariantList volumes(const Snapshot &s)
{
    QVariantList page;
    issues(page, s.storageIssues);
    for (const auto &d : s.devices) {
        const bool container = encryptedContainer(d);
        if (s.loopBacked(&d) || (!container && d.type != "crypt"))
            continue;
        if (!container && anyBacking(&d, s, [](const Device *parent) { return parent && encryptedContainer(*parent); }))
            continue;

        const bool luks = d.fs == "crypto_LUKS";
        const bool identified = luks && !d.number.isEmpty() && !d.uuid.isEmpty() && s.resolve("UUID=" + d.uuid) == &d;
        QStringList mappings, mounts, labels;
        Section details{d.path, "drive-encrypted"};
        auto describe = [&](const Device &part) {
            if (!part.label.isEmpty())
                labels << part.label;
            mounts << part.mounts;
            details.add(i18n("Type"), part.type.isEmpty() ? unknown() : part.type);
            details.add(i18n("Format"), part.fs.isEmpty() ? unknown() : part.fs);
            details.add(i18n("Capacity"), sizeText(part.bytes));
            details.add(i18n("Identifier"), part.id());
            details.add(i18n("Encryption"), encryption(&part, s));
            if (!part.parents.isEmpty())
                details.add(i18n("Backed by"), part.parents.join(", "));
            if (&part == &d && luks)
                details.add(i18n("Unlock"), mappings.isEmpty() ? i18n("No open mapping detected") : mappings.join(", "));
            details.add(i18n("Mounts"), part.mounts.isEmpty() ? i18n("None reported") : part.mounts.join(", "));
        };
        for (const auto &child : s.devices)
            if (child.type == "crypt" && child.parents.contains(d.path) && !s.loopBacked(&child))
                mappings << child.path;
        describe(d);
        for (const auto &child : s.devices) {
            if (&child == &d || encryptedContainer(child) || s.loopBacked(&child)
                || !anyBacking(&child, s, [&](const Device *p) { return p == &d; }))
                continue;
            details.add({}, child.path);
            describe(child);
        }
        mounts.removeDuplicates();
        labels.removeDuplicates();
        Section summary{d.path, "drive-encrypted"};
        if (!labels.isEmpty())
            summary.add(i18n("Label"), labels.join(", "));
        summary.add(i18n("Size"), sizeText(d.bytes));
        summary.add(i18n("Status"), !container || !mappings.isEmpty() ? i18n("Unlocked")
                    : luks ? i18n("Locked") : i18n("Encrypted container"));
        summary.add(i18n("Mount points"), mounts.isEmpty() ? i18n("Not mounted") : mounts.join(", "));
        if (luks && !identified)
            summary.add(i18n("Passphrases"), i18n("Cannot identify a unique device. Check the UUID and refresh."));
        auto item = summary.render().toMap();
        details.rows.prepend(QVariantMap{{"label", ""}, {"value", d.path}});
        item.insert("details", details.rows);
        if (identified)
            item.insert("luks", QVariantMap{{"number", d.number}, {"uuid", d.uuid}});
        const bool root = identified && s.suppliesRoot(d);
        if (identified && (d.type == "disk" || d.type == "part")
            && (root || (s.suppliesBoot(d) != true && !mounts.contains("/boot") && !mounts.contains("/boot/efi")))) {
            item.insert("driveUnlock", true);
            if (root && s.evidence.hasStartupResume())
                item.insert("unlockBlock", i18n("The current hibernation settings prevent TPM unlock of the system drive at startup."));
            else if (!root && !mappings.isEmpty())
                item.insert("unlockBlock", i18n("TPM unlock requires a locked data drive. After locking the drive, refresh this page."));
            item.insert("location", !mounts.isEmpty() ? mounts.join(", ") : labels.isEmpty() ? i18n("Not mounted") : labels.join(", "));
            if (!root && mappings.isEmpty())
                item.insert("securityKey", true);
        }
        if (root)
            item.insert("systemDrive", true);
        page << item;
    }
    if (page.isEmpty())
        page << Section{i18n("No encrypted volumes detected"), "drive-encrypted"}.render();
    return page;
}

QVariantList tpm(const Evidence &e, bool administrator)
{
    QVariantList page;
    const auto secure = e.secureBoot < 0 ? (e.secureBootDenied ? i18n("Permission denied") : unknown())
                                        : e.secureBoot ? i18n("Enabled") : i18n("Disabled");
    if (e.tpms.isEmpty()) {
        Section status{e.tpmError.isEmpty() ? i18n("No TPM detected") : i18n("TPM status unknown"), "dialog-information"};
        if (!e.tpmError.isEmpty())
            status.add({}, e.tpmError);
        status.add(i18n("Secure Boot"), secure);
        page << status.render();
    }
    for (const auto &device : e.tpms) {
        const bool modern = device.version.text == "2";
        QString title = modern ? (device.responding ? i18n("TPM 2.0 is responding") : i18n("TPM 2.0 detected"))
                               : i18n("TPM detected");
        if (e.tpms.size() > 1)
            title = i18n("%1 (%2)", title, device.path);
        Section status{title, "security-high"};
        status.add(i18n("Secure Boot"), secure);
        const bool restricted = device.accessDenied && device.logDenied;
        status.add(restricted ? i18n("TPM and boot log") : i18n("Boot event log"), reading(device.log));
        if (device.version.text == "1")
            status.add({}, i18n("The response check requires TPM 2.0."));
        if (!restricted && !device.responding && !device.access.isEmpty())
            status.add(administrator ? i18n("Administrator access") : i18n("Access"), device.access);
        if (!administrator && (device.accessDenied || device.logDenied || device.banksDenied || (e.secureBoot < 0 && e.secureBootDenied)))
            status.add({}, i18n("Choose Check as Administrator to read protected information."));

        Section details, registers;
        details.add(i18n("Device"), device.path);
        details.add(i18n("TPM major version"), reading(device.version));
        details.add(i18n("Manufacturer ID"), device.manufacturer.isEmpty() ? unknown() : device.manufacturer);
        details.add(i18n("Firmware version"), device.firmware.isEmpty() ? unknown() : device.firmware);
        details.add(i18n("Linux driver"), device.driver.isEmpty() ? unknown() : device.driver);
        details.add(i18n("PCR banks"), device.banksDenied ? i18n("Permission denied")
            : device.banks.isEmpty() ? i18n("None reported") : device.banks.keys().join(", ").toUpper());
        details.add({}, i18n("The boot log and register values alone cannot prove that this boot is trustworthy."));
        for (auto bank = device.banks.cbegin(); bank != device.banks.cend(); ++bank) {
            const auto name = bank.key().toUpper();
            if (bank.value().isEmpty())
                registers.add(name, unknown());
            for (auto value = bank.value().cbegin(); value != bank.value().cend(); ++value)
                registers.add(value.key() < 0 ? name : i18n("%1 PCR %2", name, value.key()), reading(value.value()));
        }
        auto item = status.render().toMap();
        item.insert("details", details.rows);
        item.insert("registers", registers.rows);
        page << item;
    }
    return page;
}
}

bool Snapshot::suppliesRoot(const Device &device) const
{
    for (const auto &child : devices)
        if (child.mounts.contains("/") && anyBacking(&child, *this, [&](const Device *parent) { return parent == &device; }))
            return true;
    return false;
}

bool Snapshot::loopBacked(const Device *device, const QString &path) const
{
    // A stacked mount can list the same path twice. Without a mapping, keep any possible loop hidden.
    if (!device && path.startsWith('/') && !path.startsWith("/dev/")) {
        const QFileInfo info(path);
        auto file = info.canonicalFilePath();
        if (file.isEmpty()) {
            const auto parent = info.dir().canonicalPath();
            file = QDir::cleanPath(parent.isEmpty() ? path : parent + '/' + info.fileName());
        }
        qsizetype longest = 0;
        for (const auto &candidate : devices) {
            for (const auto &mount : candidate.mounts) {
                if (mount.size() >= longest && mount.startsWith('/') && (mount.size() > longest || loopBacked(&candidate))
                    && (mount == "/" || file == mount || file.startsWith(mount + '/'))) {
                    device = &candidate;
                    longest = mount.size();
                }
            }
        }
    }
    static const QRegularExpression loop("^/dev/loop[0-9]+(p[0-9]+)?$");
    return loop.match(path).hasMatch() || anyBacking(device, *this, [](const Device *d) {
        return d && (d->type == "loop" || d->number.startsWith("7:") || loop.match(d->kernel).hasMatch() || loop.match(d->path).hasMatch());
    });
}

bool Snapshot::volatileSwap(const Swap &area) const
{
    return onZram(area, *this) || onRamDisk(area, *this) || (area.device && area.device->ephemeral);
}

static QStringList grubCommandLines(const QString &text, QString &issue, const QString &managed, bool normalOnly)
{
    issue.clear();
    const auto option = [&](const QString &key, const QString &before = {}) -> QString {
        if (!issue.isEmpty() || (normalOnly && words(before, Syntax::Assignment).contains("--")))
            return {};
        bool uncertain = false;
        auto assignment = lastAssignment(text, key, uncertain);
        QString appended;
        // Only expand our validated literal append. Parse the previous value with the same shell restrictions.
        if (!managed.isEmpty() && assignment.startsWith("GRUB_CMDLINE_LINUX=")
            && assignment == managed.section('\n', 1)
            && text.count(managed) == 1 && text.count(assignment) == 1) {
            appended = assignment.section(' ', 1).chopped(1);
            assignment = lastAssignment(text.left(text.indexOf(managed)), key, uncertain);
        }
        QString prefix;
        const auto parsed = words(assignment, Syntax::Assignment, &prefix);
        if (uncertain || (!assignment.isEmpty() && parsed.size() != 1)) {
            issue = i18n("Incomplete GRUB command line. Check the generated boot entry.");
            return {};
        }
        if (!prefix.isEmpty() && (!normalOnly || !words(before + prefix, Syntax::Assignment).contains("--"))) {
            issue = i18n("GRUB refers to another command line. Check the generated boot entry.");
            return {};
        }
        auto value = parsed.value(0).section('=', 1);
        if (!appended.isEmpty())
            value += ' ' + appended;
        return value;
    };
    const auto common = option("GRUB_CMDLINE_LINUX=");
    const auto defaults = option("GRUB_CMDLINE_LINUX_DEFAULT=", common + ' ');
    QStringList lines{common + ' ' + defaults};
    if (normalOnly)
        return lines;

    // A -- or a comment ends only its own entry. GRUB prepends recovery flags.
    const auto recovery = option("GRUB_CMDLINE_LINUX_RECOVERY=");
    if (!recovery.isEmpty())
        lines << recovery + ' ' + common;
    const auto xen = option("GRUB_CMDLINE_LINUX_XEN_REPLACE=");
    const auto xenDefaults = option("GRUB_CMDLINE_LINUX_XEN_REPLACE_DEFAULT=");
    if (!xen.isEmpty() || !xenDefaults.isEmpty()) {
        const auto &base = xen.isEmpty() ? common : xen;
        lines << base + ' ' + (xenDefaults.isEmpty() ? defaults : xenDefaults);
        if (!recovery.isEmpty())
            lines << recovery + ' ' + base;
    }
    return lines;
}

QStringList Sleep::grubArguments(const QString &text, QString &issue, const QString &managed)
{
    return resumeArguments(words(grubCommandLines(text, issue, managed, true).first(), Syntax::Assignment));
}

QString Evidence::zswapOption() const
{
    static const QRegularExpression option(R"(^zswap\.enabled=(?i:0|1|y|n|on|off|yes|no)\z)");
    QString result;
    for (const auto &arg : words(commandLine.text, Syntax::Kernel)) {
        if (arg == "--")
            break;
        if (option.match(arg).hasMatch())
            result = arg;
    }
    return result;
}

QStringList Sleep::kernelArguments(const QString &line)
{
    return resumeArguments(words(line, Syntax::Kernel));
}

// The systemd resume generator reads userspace arguments after -- as well.
// Never display this additional input or use it to choose a device.
static QStringList generatorArguments(const QStringList &args)
{
    // initramfs-tools also splits grouped arguments at whitespace.
    const auto fields = args.join(' ').split(QRegularExpression("[ \t]+"));
    return fields.filter(QRegularExpression("^(?:noresume$|resume=|resume[-_]offset=)"));
}

QStringList Sleep::startupArguments(const QString &line)
{
    return kernelArguments(line) + generatorArguments(words(line, Syntax::Generator));
}

QStringList Sleep::startupOverrides(const QString &grub, const QString &cmdline, QString &issue, const QString &managed)
{
    auto lines = cmdline.split('\n');
    lines.removeIf([](const QString &line) { return line.trimmed().startsWith('#'); });
    auto result = startupArguments(lines.join(' '));
    for (const auto &line : grubCommandLines(grub, issue, managed, false)) {
        auto args = words(line, Syntax::Assignment);
        result += resumeArguments(args) + generatorArguments(args);
        // GRUB quotes arguments containing spaces before Linux splits the command line by byte.
        for (auto &arg : args) {
            arg.replace("\\", "\\\\").replace("'", "\\'").replace("\"", "\\\"");
            if (arg.contains(' '))
                arg = '"' + arg + '"';
        }
        result += kernelArguments(args.join(' '));
    }
    return result;
}

Pages makePages(Snapshot &s, bool administrator)
{
    Pages pages;
    swapPages(pages, s, administrator);
    pages["diskencryption"] = volumes(s);
    pages["tpm"] = tpm(s.evidence, administrator);
    Section unlock{i18n("Drive unlock"), "drive-encrypted"};
    QVariantList drives;
    QStringList reasons;
    for (const auto &volume : pages["diskencryption"]) {
        const auto drive = volume.toMap();
        if (drive.value("driveUnlock").toBool())
            drives << volume;
        if (drive.contains("unlockBlock"))
            reasons << drive["unlockBlock"].toString();
    }
    if (!drives.isEmpty()) {
        reasons.removeDuplicates();
        for (const auto &reason : reasons)
            unlock.add({}, reason);
        auto section = unlock.render().toMap();
        section.insert("drives", drives);
        pages["tpm"] << section;
    }
    return pages;
}
