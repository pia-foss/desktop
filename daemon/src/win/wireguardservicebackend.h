// Copyright (c) 2026 Private Internet Access, Inc.
//
// This file is part of the Private Internet Access Desktop Client.
//
// The Private Internet Access Desktop Client is free software: you can
// redistribute it and/or modify it under the terms of the GNU General Public
// License as published by the Free Software Foundation, either version 3 of
// the License, or (at your option) any later version.
//
// The Private Internet Access Desktop Client is distributed in the hope that
// it will be useful, but WITHOUT ANY WARRANTY; without even the implied
// warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with the Private Internet Access Desktop Client.  If not, see
// <https://www.gnu.org/licenses/>.

#include <common/src/common.h>
#line HEADER_FILE("wireguardservicebackend.h")

#ifndef WIREGUARDSERVICEBACKEND_H
#define WIREGUARDSERVICEBACKEND_H

#include "../wireguardbackend.h"
#include "../wireguarduapi.h"
#include <common/src/async.h>

// WireguardServiceBackend is a Wireguard userspace implementation using the
// Windows service backend.
//
// Two services are used, selected by the obfuscation requirement:
// - WireGuard-NT (kernel driver) for plain WireGuard.  Configuration occurs by
//   writing a config file specified on the service's command line; status uses
//   CLI-based retrieval via wgservice.exe /getconfig (JSON output).
// - AmneziaWG (amneziawg-go + Wintun) for obfuscated WireGuard, since
//   WireGuard-NT cannot apply Amnezia parameters.  Status uses the WireGuard
//   userspace IPC protocol over the service's named pipe.
class WireguardServiceBackend : public WireguardBackend
{
    Q_OBJECT
    CLASS_LOGGING_CATEGORY("wireguardservicebackend")

private:
    // If we're still actively doing initial cleanup, we can't connect yet.
    // Cleanup usually doesn't take a long time, but SCM and wgservice have been
    // known to take a while to start/stop in some cases, and we don't want the
    // cleanup step to occur while connected or connecting.
    static bool _doingInitialCleanup;

    static void cleanFile(const Path &file, const QString &traceName);

    static Async<void> asyncCleanup(const wchar_t *serviceName);

public:
    // Do cleanup of this method in case anything was left over from a crashed
    // daemon (stops the PIA WG services if they are running).
    static void cleanup();

public:
    // amnezia selects the AmneziaWG service instead of WireGuard-NT.
    explicit WireguardServiceBackend(bool amnezia);
    virtual ~WireguardServiceBackend() override;

private:
    // Path of the UAPI named pipe exposed by the AmneziaWG service.
    static QString amneziaPipePath();

    const wchar_t *serviceName() const;
    Path serviceExecutable() const;

public:
    virtual auto createInterface(wg_device &wgDev,
                                 const std::optional<AmneziaObfuscation> &obfuscation,
                                 const QPair<QHostAddress, int> &peerIpNet)
        -> Async<std::shared_ptr<NetworkAdapter>> override;

    virtual Async<WgDevPtr> getStatus() override;

    virtual Async<void> shutdown() override;

private:
    bool _amnezia;
};

#endif
