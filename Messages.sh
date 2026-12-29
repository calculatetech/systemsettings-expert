#!/bin/sh
$XGETTEXT -LC++ -ki18n -ki18nd:2 core/*.cpp kcms/ui/*.qml -o "$podir/plasma-system-extensions.pot"
