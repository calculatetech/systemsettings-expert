// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once
#include "snapshot.h"

namespace Sleep {
std::optional<bool> diskSupport(const Evidence &e);
inline const QString grub = "/etc/default/grub.d/99-plasma-resume.cfg";
inline const QString init = "/etc/initramfs-tools/conf.d/zz-plasma-resume";
inline const QString policy = "/etc/systemd/sleep.conf.d/90-plasma.conf";
QString bootConfig(const QString &path, const QString &uuid, quint64 pages);
QString initConfig(const QString &uuid);
QString sleepConfig(bool enabled, int minutes, const QString &mode);
QString policyBlock(const Evidence &e);
QString policyConfig(bool enabled, int minutes, const QString &mode);
QVariantMap settings(const Snapshot &s);
QStringList kernelArguments(const QString &line);
QStringList startupArguments(const QString &line);
QStringList startupOverrides(const QString &grub, const QString &cmdline, QString &issue, const QString &managed = {});
QStringList grubArguments(const QString &text, QString &issue, const QString &managed = {});
QVariantMap settings(const Evidence &e);
}
