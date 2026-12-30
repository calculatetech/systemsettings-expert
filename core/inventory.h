// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "probe.h"
#include "setup.h"
#include <QFutureWatcher>
#include <QMap>
#include <QVariant>

using Pages = QMap<QString, QVariantList>;

class Inventory : public QObject
{
    Q_OBJECT

public:
    static Inventory &instance(const Probe *source = nullptr);
    void refresh(bool administrator = false);
    bool privileged = false;
    QString accessError;
    bool busy() const { return refreshing; }
    Pages pages;
    QVariantMap setup;

Q_SIGNALS:
    void changed();

private:
    explicit Inventory(const Probe &probe);
    const Probe &probe;
    struct Result {
        Pages pages;
        QVariantMap setup;
        bool privileged = false;
        QString error;
    };
    bool refreshing = false;
    QFutureWatcher<Result> pending;
};
