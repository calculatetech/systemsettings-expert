#!/bin/sh
# SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
# SPDX-License-Identifier: LGPL-2.1-or-later

$XGETTEXT -LC++ -ki18n -ki18nd:2 core/*.cpp kcms/ui/*.qml -o "$podir/plasma-system-extensions.pot"
