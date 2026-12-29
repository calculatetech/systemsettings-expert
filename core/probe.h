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
    Reading grub, kernelCmdline;
    QList<Unit> units;
    QStringList unitErrors;
    QList<Tpm> tpms;
    QString tpmError;
};

struct Mapping {
    QString device, filesystem;
    Reading position; // Btrfs returns pages. FIEMAP returns bytes.
    long pageSize = 0;
};

class Probe
{
public:
    virtual ~Probe() = default;
    virtual Evidence collect() const;
    virtual Mapping mapFile(const QString &path) const;
};
