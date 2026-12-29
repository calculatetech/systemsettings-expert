// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "inventory.h"
#include <optional>

struct Device {
    QString path, kernel, number, type, fs, uuid, partUuid, label, partLabel;
    QStringList mounts, parents;
    qint64 bytes = -1;
    bool encrypted = false;
    std::optional<QString> ephemeral;
    bool allKeysPersistent = true;

    QString id() const;
    bool matches(const QString &spec) const;
};

struct Swap {
    QString path;
    const Device *device = nullptr;
    bool file = false;
    bool zram = false;
    bool active = false;
    qint64 size = -1, used = -1;
    QString priority;
    QStringList configuration;
    QString filesystem, backing, mapError, role;
    std::optional<quint64> pages;
};

struct Snapshot {
    Evidence evidence;
    QMap<QString, Device> devices;
    QMap<QString, Swap> swaps;
    QMap<QString, qint64> memory;
    QStringList storageIssues, swapIssues;
    bool activityKnown = false;

    const Device *resolve(const QString &spec) const;
    Swap &area(const QString &spec);
};

Pages makePages(Snapshot &snapshot);
