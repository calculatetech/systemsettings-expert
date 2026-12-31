// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "sleep.h"
#include <KLocalizedString>
#include <QRegularExpression>
#include <algorithm>

namespace Sleep {
QString bootConfig(const QString &path, const QString &uuid, quint64 pages)
{
    QString args = "noresume";
    if (!uuid.isEmpty()) {
        args = "resume=UUID=" + uuid;
        if (pages)
            args += " resume_offset=" + QString::number(pages);
    }
    return "# Plasma System Extensions " + path + "\nGRUB_CMDLINE_LINUX=\"$GRUB_CMDLINE_LINUX " + args + '"';
}

QString initConfig(const QString &uuid)
{
    return "# Plasma System Extensions\nRESUME=" + (uuid.isEmpty() ? QString("none") : "UUID=" + uuid);
}

QString sleepConfig(bool enabled, int minutes, const QString &mode)
{
    QString text = "# Plasma System Extensions\n[Sleep]\nAllowHibernation=";
    text += enabled ? "yes" : "no";
    text += minutes ? "\nAllowSuspendThenHibernate=yes\nHibernateDelaySec=" + QString::number(minutes) + "min"
                    : "\nAllowSuspendThenHibernate=no";
    if (!mode.isEmpty())
        text += "\nHibernateMode=" + mode;
    return text;
}

// A policy-only change must never claim ownership of the boot target.
QString policyConfig(bool enabled, int minutes, const QString &mode)
{
    auto text = sleepConfig(enabled, std::max(0, minutes), {});
    if (minutes == -1) {
        if (enabled)
            text.replace("AllowSuspendThenHibernate=no", "AllowSuspendThenHibernate=yes");
        else
            text += "\n# Automatic delay";
    }
    text.replace("# Plasma System Extensions", "# Plasma System Extensions sleep policy");
    text += "\nHibernateMode=" + mode;
    if (!enabled)
        text.replace("AllowSuspendThenHibernate=yes", "AllowSuspendThenHibernate=no");
    return text;
}

std::optional<bool> diskSupport(const Evidence &e)
{
    if (!e.states.error.isEmpty() || e.states.text.isEmpty())
        return std::nullopt;
    if (!e.states.text.simplified().split(' ').contains("disk"))
        return false;
    if (!e.sleepModesError.isEmpty())
        return std::nullopt;
    return !e.sleepModes.isEmpty();
}

QVariantMap settings(const Evidence &e)
{
    const auto &g = e.sleepGrub;
    const bool configured = !g.isNull();
    const auto path = g.section('\n', 0, 0).mid(QString("# Plasma System Extensions ").size());
    const auto uuid = g.section("resume=UUID=", 1).section(' ', 0, 0).remove('"');
    const auto pages = g.section("resume_offset=", 1).remove('"').toULongLong();
    const auto minutes = e.sleepPolicy.section("HibernateDelaySec=", 1).section("min", 0, 0).toInt();
    const auto mode = e.sleepPolicy.section("HibernateMode=", 1).section('\n', 0, 0);
    const bool enabled = configured && !uuid.isEmpty();
    QString error = e.sleepError;
    if (configured || !e.sleepInit.isNull() || !e.sleepPolicy.isNull()) {
        if (minutes < 0 || minutes > 1440 || (!mode.isEmpty() && !QRegularExpression("^(platform|shutdown|reboot|suspend)$").match(mode).hasMatch())
            || (!enabled && (!path.isEmpty() || minutes || !mode.isEmpty() || pages))
            || (enabled && (path.isEmpty() || !QRegularExpression("^[A-Za-z0-9-]+$").match(uuid).hasMatch()))
            || g != bootConfig(path, uuid, pages) || e.sleepInit != initConfig(uuid)
            || e.sleepPolicy != sleepConfig(enabled, minutes, mode)) {
            error = i18n("The managed boot or sleep files have changed. Check them before applying settings.");
            // Invalid boot files can contain arbitrary text where a target path was expected.
            if (configured || !e.sleepInit.isNull())
                return {{"error", error}, {"unknown", true}};
        }
    }
    const auto states = e.states.text.simplified().split(' ');
    const bool known = e.states.error.isEmpty() && !e.states.text.isEmpty();
    const auto support = diskSupport(e);
    const bool disk = support.value_or(false);
    const bool suspend = known && states.contains("mem");
    const bool locked = e.lockdown.error.isEmpty() && (e.lockdown.text.contains("[integrity]") || e.lockdown.text.contains("[confidentiality]"));
    QString reason;
    if (!support)
        reason = i18n("Could not check whether the kernel offers hibernation.");
    else if (states.contains("disk") && !disk)
        reason = i18n("No usable hibernation mode was found. Check /sys/power/disk.");
    else if (!disk && locked)
        reason = e.secureBoot == 1
            ? i18n("Secure Boot is on. The kernel does not offer hibernation. Lockdown can block it even with enough swap.")
            : i18n("The kernel does not offer hibernation. Lockdown can block it even with enough swap.");
    else if (!disk)
        reason = i18n("The kernel does not offer hibernation.");
    const auto args = kernelArguments(e.commandLine.text);
    const bool pending = configured && (enabled
        ? args.size() != (pages ? 2 : 1) || !args.contains("resume=UUID=" + uuid)
            || (pages && !args.contains("resume_offset=" + QString::number(pages)))
        : args != QStringList{"noresume"});
    return {{"supported", disk}, {"suspend", suspend}, {"locked", locked}, {"reason", reason},
            {"canRequest", e.logind.text == "yes" || e.logind.text == "challenge"},
            {"enabled", enabled}, {"path", path}, {"uuid", uuid}, {"offset", QString::number(pages)},
            {"modeAvailable", mode.isEmpty() || e.sleepModes.contains(mode)},
            {"minutes", minutes}, {"mode", mode}, {"modes", e.sleepModes}, {"error", error}, {"pending", pending}};
}

QString policyBlock(const Evidence &e)
{
    auto lines = e.sleepPolicy.split('\n');
    lines.removeIf([](const QString &line) { return line.startsWith('#'); });
    return "# " + policy + "\n" + lines.join('\n');
}

static QMap<QString, QString> sleepOptions(const QString &text, QString &warning)
{
    // cat-config emits files in load order. Only [Sleep] controls these options.
    QMap<QString, QString> options;
    bool inSleep = false;
    QString pending;
    for (const auto &raw : text.split('\n')) {
        if (raw.startsWith("# /"))
            pending.clear();
        pending += raw;
        auto end = pending.size();
        while (end && pending.at(end - 1) == '\\')
            --end;
        if ((pending.size() - end) % 2) {
            pending.back() = ' ';
            continue;
        }
        const auto line = pending.trimmed();
        pending.clear();
        // --tldr strips ordinary comments and leaves the filename before each drop-in.
        if (line.startsWith("# /") || line.startsWith('['))
            inSleep = line == "[Sleep]";
        else if (inSleep && line.contains('=') && !line.startsWith('#') && !line.startsWith(';')) {
            const auto key = line.section('=', 0, 0).trimmed();
            const auto value = line.section('=', 1).trimmed();
            if (key == "AllowHibernation" || key == "AllowSuspendThenHibernate" || key == "AllowHybridSleep" || key == "AllowSuspend") {
                const auto flag = value.toLower();
                if (flag.isEmpty())
                    options.remove(key);
                else if (flag == "no" || flag == "false" || flag == "0" || flag == "off")
                    options[key] = "no";
                else if (flag == "yes" || flag == "true" || flag == "1" || flag == "on")
                    options[key] = "yes";
                else
                    warning = i18n("Check existing systemd sleep overrides before changing policy.");
            } else if (key == "HibernateMode" || key == "HibernateDelaySec") {
                options[key] = value;
            }
        }
    }
    return options;
}

static QVariantMap effectivePolicy(const Snapshot &s, QVariantMap result)
{
    const auto &e = s.evidence;
    QString warning;
    const auto options = sleepOptions(e.systemSleep.text, warning);
    result["warning"] = warning;
    const bool enabled = options.value("AllowHibernation") != "no";
    const auto mode = options.value("HibernateMode").simplified();
    auto modes = e.sleepModes;
    const auto order = mode.split(' ', Qt::SkipEmptyParts);
    if (order.size() > 1 && std::ranges::all_of(order, [&](const auto &item) { return e.sleepModes.contains(item); }))
        modes << mode;
    result["modes"] = modes;
    const auto delay = options.value("HibernateDelaySec");
    auto inherited = e.systemSleep.text;
    if (!e.sleepPolicy.isEmpty())
        inherited.remove(policyBlock(e));
    result["automaticDelay"] = result["policyOnly"].toBool() && sleepOptions(inherited, warning).value("HibernateDelaySec").isEmpty();
    const bool suspendFirst = options.contains("AllowSuspendThenHibernate") ? options.value("AllowSuspendThenHibernate") == "yes"
        : enabled && options.value("AllowSuspend") != "no";
    result["suspendFirst"] = suspendFirst;
    // Zero disables suspend first. Minus one keeps systemd's automatic wake-up time.
    const bool inheritedDelay = !options.contains("AllowSuspendThenHibernate") && options.value("AllowSuspend") != "no"
        && !delay.isEmpty();
    const bool delayed = suspendFirst || (!enabled && (inheritedDelay || e.sleepPolicy.contains("HibernateDelaySec=")
                                                       || e.sleepPolicy.contains("# Automatic delay")));
    const int minutes = !delayed ? 0 : delay.isEmpty() ? -1 : Probe::delayMinutes(delay);
    result["enabled"] = enabled;
    result["minutes"] = minutes;
    result["mode"] = mode;
    result["modeAvailable"] = mode.isEmpty() || modes.contains(mode);
    if (delayed && !minutes)
        result["invalidDelay"] = i18n("Choose a delay in whole minutes before applying sleep settings.");
    if (!result["policyOnly"].toBool())
        return result;
    result["error"] = e.systemSleep.error;
    if (e.resume.text == "0:0") {
        const auto prefix = warning.isEmpty() ? QString() : warning + '\n';
        const bool disk = std::ranges::any_of(s.swaps, &Swap::activeOrStartupDisk);
        if (!options.contains("AllowHibernation") && !result["canRequest"].toBool()) {
            if (e.logind.text == "na") {
                // An unavailable request can reflect current usage. Allow growth when every disk is too small.
                const auto ram = s.memory.value("MemTotal", -1);
                const bool potential = std::ranges::any_of(s.swaps, [ram](const Swap &area) {
                    return area.activeOrStartupDisk() && (area.size < 0 || area.size >= ram);
                });
                result["enabled"] = potential && result["supported"].toBool();
                if (result["enabled"].toBool())
                    result["warning"] = prefix + i18n("Hibernation is enabled, but the system cannot hibernate right now.");
                else if (potential)
                    result["error"] = result["reason"];
            } else {
                result["enabled"] = false;
                if (disk)
                    result["error"] = i18n("Check as Administrator to confirm hibernation support. The session cannot request it now.");
            }
        }
        // Both combined modes can explicitly override AllowHibernation=no.
        if (disk && !result["enabled"].toBool()
            && (options.value("AllowHybridSleep") == "yes" || options.value("AllowSuspendThenHibernate") == "yes")) {
            result["protectAuto"] = true;
            result["warning"] = prefix + i18n("Hybrid sleep or suspend-then-hibernate still needs swap. Check the system sleep settings.");
        }
    }
    // A policy without a fixed delay inherits changes from earlier drop-ins.
    const int savedMinutes = delayed && !e.sleepPolicy.contains("HibernateDelaySec=") ? -1 : minutes;
    if (!e.sleepPolicy.isNull() && (e.sleepPolicy != policyConfig(enabled, savedMinutes, mode)
        || !e.systemSleep.text.contains(policyBlock(e))))
        result["error"] = i18n("The managed boot or sleep files have changed. Check them before applying settings.");
    return result;
}

QVariantMap settings(const Snapshot &s)
{
    const auto &e = s.evidence;
    auto result = settings(e);
    if (!e.systemSleep.error.isEmpty()) {
        result["error"] = e.systemSleep.error;
        result["unknown"] = true;
        result["enabled"] = false;
        result["minutes"] = 0;
        result["mode"] = QString();
        return result;
    }
    if (!e.sleepGrub.isNull() || !e.sleepInit.isNull()) {
        // Keep boot ownership, integrity errors and pending restart independent of sleep overrides.
        if (result["enabled"].toBool() && !e.systemSleep.text.isEmpty())
            return effectivePolicy(s, result);
        return result;
    }

    if (e.resume.text == "0:0" && e.resume.error.isEmpty()) {
        const bool supported = e.automaticResume && e.commandLine.error.isEmpty() && startupArguments(e.commandLine.text).isEmpty();
        // An unknown offset prevents selection, but does not turn off the effective policy.
        const bool saved = e.sleepPolicy.startsWith("# Plasma System Extensions sleep policy\n");
        if (!supported && !saved)
            return result;
        const bool startup = supported && e.allowsAutomaticResume();
        const bool automatic = startup && e.offset.error.isEmpty() && e.offset.text == "0";
        result["policyOnly"] = true;
        result["automatic"] = automatic;
        const Swap *target = nullptr;
        if (automatic && s.activityKnown) {
            for (const auto &area : s.swaps) {
                // A stopped area can compete again after the next boot.
                if (!area.activeOrStartupDisk())
                    continue;
                if (!area.active || target) {
                    target = nullptr;
                    break;
                }
                target = &area;
            }
        }
        if (target && !target->pages) {
            result["mappingIssue"] = target->mapError == i18n("Permission denied")
                ? i18n("Choose Check as Administrator to verify the swap file location.") : target->mapError;
        } else if (target && target->device && !s.volatileSwap(*target) && !s.loopBacked(target->device)
            && !target->device->uuid.isEmpty() && s.resolve("UUID=" + target->device->uuid) == target->device) {
            result["path"] = target->path;
            result["uuid"] = target->device->uuid;
            result["offset"] = QString::number(*target->pages);
        }
        result = effectivePolicy(s, result);
        // Missing state or mode information cannot rule out a resume target.
        const bool noDisk = e.states.error.isEmpty() && !e.states.text.isEmpty()
            && !e.states.text.simplified().split(' ').contains("disk");
        if (result["enabled"].toBool() || (!noDisk && !result["error"].toString().isEmpty()))
            result["protectAuto"] = true;
        if (!startup && !saved && !result["enabled"].toBool() && result["error"].toString().isEmpty())
            result["error"] = e.sleepError;
        return result;
    }
    result["policyOnly"] = true;
    result["error"] = i18n("Cannot verify the current resume target. Refresh and try again.");
    const auto *device = s.resolve(e.resume.text);
    if (!device || !e.resume.error.isEmpty() || !e.offset.error.isEmpty()
        || !e.commandLine.error.isEmpty() || !s.activityKnown)
        return result;
    bool valid = false;
    const auto offset = e.offset.text.toULongLong(&valid);
    const auto args = kernelArguments(e.commandLine.text);
    for (const auto &arg : args) {
        if (arg.startsWith("resume=") && s.resolve(arg.mid(7)) == device)
            continue;
        if (arg == "resume_offset=" + QString::number(offset))
            continue;
        valid = false;
    }
    const Swap *target = nullptr;
    for (const auto &area : s.swaps) {
        if (!area.active || area.device != device || s.volatileSwap(area) || area.file != (offset != 0)
            || (area.pages && *area.pages != offset))
            continue;
        if (target) {
            valid = false;
            break;
        }
        target = &area;
    }
    if (!target || !valid)
        return result;
    result["path"] = target->path;
    result["uuid"] = device->uuid;
    result["offset"] = QString::number(offset);

    return effectivePolicy(s, result);
}
}
