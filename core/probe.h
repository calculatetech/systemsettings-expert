// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QList>
#include <QMap>
#include <QString>

struct Reading {
    QString text;
    QString error;
};

struct Unit {
    QString path;
    Reading contents;
};

struct Tpm {
    QString path;
    Reading version;
    QString access, driver, manufacturer, firmware;
    bool responding = false;
    Reading log;
    QMap<QString, QMap<int, Reading>> banks;
    bool accessDenied = false, logDenied = false, banksDenied = false;
};

struct ZswapBoot {
    int value = -1; // System default. An invalid or unknown rule is -2.
    QString path, stamp, error;
    QByteArray original;
    qsizetype line = -1;
    bool removable = false;
    int mode = 0644;
    QByteArray updated(int setting) const;
};

struct Evidence {
    Reading memory, swaps, blocks, fstab, crypttab, commandLine, initResume;
    Reading resume, offset, states, logind;
    Reading lockdown;
    int secureBoot = -1;
    bool secureBootDenied = false;
    Reading grub, kernelCmdline;
    QList<Unit> units;
    QStringList wantedUnits, unitErrors;
    QList<Tpm> tpms;
    QString tpmError;
    QString sleepGrub, sleepInit, sleepPolicy, sleepError;
    Reading systemSleep;
    QStringList sleepModes;
    QString sleepModesError;
    bool automaticResume = false;
    QString rootFs, rootIdentity, newPath, newBacking, fileIssue;
    qint64 freeBytes = -1;
    int compression = -1;
    QString compressionError;
    ZswapBoot zswap;
    bool zramSupport = false, zramManaged = false;
    QByteArray fstabBytes;

    bool hasStartupResume() const;
    bool allowsAutomaticResume() const;
    QString zswapOption() const;
};

struct Mapping {
    QString device, filesystem;
    Reading position; // Btrfs returns pages. FIEMAP returns bytes.
    long pageSize = 0;
};

QStringList swapFields(const QString &line);
QString storageTool(const QString &path);
QString btrfsTool();
QString btrfsRestorecon();
QString btrfsIssue(const QString &path);

class Probe
{
public:
    enum Purpose { Storage, Display };
    explicit Probe(Purpose purpose = Storage) : purpose(purpose) {}
    static void readTpms(Evidence &e, const QString &root = {});
    static void readBootFlags(Evidence &e, const QString &root = {});
    static void readZswap(Evidence &e);
    virtual ~Probe() = default;
    static Evidence activity();
    static int delayMinutes(const QString &duration);
    virtual Evidence collect() const;
    virtual Mapping mapFile(const QString &path) const;
private:
    Purpose purpose;
};
