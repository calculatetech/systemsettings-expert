// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "luks.h"
#include "snapshot.h"

bool preserveAttributes(const QString &path, int replacement = -1);

namespace Luks {
QString checkBoot(const Snapshot &s, const Device &root, Volume &volume);
struct Startup {
    QString summary, action, key;
    bool enroll = false;
    QByteArray keyIdentity, crypt, mounts, nextCrypt, nextMounts;
    void plan(const Snapshot &s, const Device &disk, Volume &volume);
    QString apply(const Volume &volume, const QString &stamp, int slot, Credentials &keys,
                  const std::function<bool()> &stillCurrent) const;
};
}
