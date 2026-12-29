// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QList>
#include <QString>

struct Reading {
    QString text;
    QString error;
};

struct Unit {
    QString path;
    Reading contents;
    bool wanted;
};

struct Tpm {
    QString path;
    Reading version;
    QString access;
};

struct Evidence {
    Reading memory, swaps, blocks, fstab, crypttab, commandLine, initResume;
    Reading resume, offset, states, logind;
    Reading lockdown;
    int secureBoot = -1;
    Reading grub, kernelCmdline;
    QList<Unit> units;
    QStringList unitErrors;
    QList<Tpm> tpms;
    QString tpmError;
    QString sleepGrub, sleepInit, sleepPolicy, sleepError;
    Reading systemSleep;
    QStringList sleepModes;
    QString rootFs, rootIdentity, newPath, fileIssue;
    qint64 freeBytes = -1;
    int compression = -1;
    bool zramSupport = false, zramManaged = false;
    QByteArray fstabBytes;
};

struct Mapping {
    QString device, filesystem;
    Reading position; // Btrfs returns pages. FIEMAP returns bytes.
    long pageSize = 0;
};

QString btrfsIssue(const QString &path);

class Probe
{
public:
    virtual ~Probe() = default;
    static Evidence activity();
    static int delayMinutes(const QString &duration);
    virtual Evidence collect() const;
    virtual Mapping mapFile(const QString &path) const;
};
