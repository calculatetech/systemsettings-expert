// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <QByteArray>
#include <cstring>
#include <sys/socket.h>
#include <sys/random.h>

namespace Luks {
// One local packet. No secrets are serialized in the D-Bus message.
struct Credentials {
    char current[4097]{}, recovery[4097]{}, replacement[4097]{};
    Credentials() = default;
    Credentials(const Credentials &) = delete;
    ~Credentials() { explicit_bzero(this, sizeof(*this)); }

    bool generate()
    {
        unsigned char bytes[16]{};
        const bool ok = getrandom(bytes, sizeof(bytes), 0) == sizeof(bytes);
        if (ok) {
            auto *out = replacement;
            constexpr char digits[] = "0123456789abcdef";
            for (size_t i = 0; i < sizeof(bytes); ++i) {
                if (i && i % 2 == 0)
                    *out++ = '-';
                *out++ = digits[bytes[i] >> 4];
                *out++ = digits[bytes[i] & 15];
            }
            *out = 0;
        }
        explicit_bzero(bytes, sizeof(bytes));
        return ok;
    }

    bool sendTo(int fd) const
    {
        return send(fd, this, sizeof(*this), MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof(*this);
    }

    bool receive(int fd, bool allowEmpty = false)
    {
        int kind, domain;
        socklen_t len = sizeof(kind);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &len) || kind != SOCK_SEQPACKET
            || getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) || domain != AF_UNIX
            || recv(fd, this, sizeof(*this), MSG_TRUNC | MSG_DONTWAIT) != sizeof(*this))
            return false;
        for (auto &field : {current, recovery, replacement}) {
            const auto size = strnlen(field, sizeof(current));
            if (size == sizeof(current))
                return false;
            for (size_t i = size; i < sizeof(current); ++i)
                if (field[i])
                    return false;
        }
        return allowEmpty || current[0];
    }
};
}
