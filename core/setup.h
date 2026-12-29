// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QVariantMap>

struct Snapshot;
struct Evidence;

struct Target {
    QString path, spec, stamp, number;
    bool create = false, active = false, boot = false, protectedResume = false;
    int size = 0;
    QString uuid;
    bool eligible = false, repairable = false, invalidPriority = false;
    int priority = -1, bootPriority = -1, line = -1;
    qint64 used = 0;
};

struct Setup {
    QList<Target> targets;
    QVariantMap view;
    QByteArray fstab;
    qint64 available = -1;
    int limit = 0;
    QString filesystem;
    int compression = -1;
};

void probeSetup(Evidence &);
bool canStopSwap(qint64 available, qint64 used);
Setup swapSetup(const Snapshot &);
QByteArray startupTable(const Setup &, const Target &, bool boot, int priority);
