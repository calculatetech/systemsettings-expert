// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "credentials.h"
#include <QVariantMap>
#include <functional>
#include <optional>

namespace Luks {
inline constexpr int startupKeySize = 39;

struct Volume {
    QString path, uuid;
    QByteArray dependencies;
    bool pinned = false;
    std::optional<bool> boot = false;
    bool offline = false;
    bool root = false;
    QString bootIssue;
    QByteArray keyDevice;
    bool keyPin = false;
    bool keyTool = false;
    bool operator==(const Volume &) const = default;
};
void probeSecurityKey(Volume &volume);
QVariantMap inspect(const Volume &volume, const QString &directory);
QString apply(const Volume &volume, const QString &directory, const QString &stamp, const QString &action,
              int slot, int recovery, const Credentials &keys, const std::function<bool()> &stillCurrent, bool *success = nullptr);
}
