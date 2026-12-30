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
    bool managed = false;
    bool atBoot = false;
    QList<int> bootLines;
    QString filesystem, backing, mapError, role;
    std::optional<quint64> pages;

    bool activeOrStartupDisk() const { return !zram && (active || atBoot); }
};

struct Snapshot {
    Evidence evidence;
    QMap<QString, Device> devices;
    QMap<QString, Swap> swaps;
    QMap<QString, qint64> memory;
    QStringList storageIssues, swapIssues;
    bool activityKnown = false;

    const Device *resolve(const QString &spec) const;
    bool suppliesRoot(const Device &device) const;
    std::optional<bool> suppliesBoot(const Device &) const;
    bool fixedSlot(const Device &) const;
    bool loopBacked(const Device *device, const QString &path = {}) const;
    bool volatileSwap(const Swap &area) const;
    Swap &area(const QString &spec);
};

bool enoughMemoryToStop(const QString &path, const Evidence &activity);
void scan(Snapshot &, const Probe &);
Pages makePages(Snapshot &snapshot, bool administrator = false);
