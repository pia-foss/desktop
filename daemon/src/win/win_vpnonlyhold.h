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
#line HEADER_FILE("win/win_vpnonlyhold.h")

#ifndef WIN_VPNONLYHOLD_H
#define WIN_VPNONLYHOLD_H
#pragma once

#include <common/src/settings/splittunnel.h>
#include <kapps_core/src/util.h>
#include <QVector>

// VpnOnlyHold keeps "Only VPN" rules in force while the VPN is enabled.
//
// An "Only VPN" app must not lose its protection because of a settings change
// while it's running - turning off split tunnel, removing the app, or changing
// it to "Bypass VPN" would otherwise let it connect outside the VPN right away.
// Instead, those changes wait until the user reconnects or disconnects.
//
// - Rules that are added apply immediately, and are then held too.
// - When the user reconnects, the old rules are kept until the new connection is
//   established.
// - Reconnects that the user didn't ask for (network changes, connection loss,
//   etc.) don't release anything.
// - When the VPN is disabled, the rules from the settings are used directly.
//
// This only holds "Only VPN" rules.  Changes in "Bypass VPN" rules apply
// immediately, since they can't cause an "Only VPN" app to leak.
class VpnOnlyHold
{
public:
    using Rules = QVector<SplitTunnelRule>;

public:
    // Update with the current state.  'rules' are the rules from the settings;
    // they're ignored if splitTunnelEnabled is false.
    void update(bool vpnEnabled, bool splitTunnelEnabled, const Rules &rules);

    // The user asked to connect or reconnect with the current settings.
    void userConnecting();

    // A connection was established.
    void connected();

    // The rules to enforce - the rules from the settings, and any held rules.
    const Rules &effectiveRules() const {return _effective;}

    // The rules whose processes the callout driver should track - the effective
    // rules, and the rules from the settings even if split tunnel is off.
    Rules trackedRules() const;

    // Whether any "Only VPN" rules are in force.  If so, split tunnel has to
    // stay active even if it is off in the settings.
    bool hasVpnOnlyRules() const;

    // Whether any rules are being held that the user has removed, and that
    // won't be released by a reconnect that's already in progress.
    bool reconnectNeeded() const;

private:
    Rules currentVpnOnly() const;
    void updateEffective();

private:
    // Rules from the settings, including when split tunnel is off
    Rules _settings;
    // Rules from the settings; empty if split tunnel is off
    Rules _current;
    // "Only VPN" rules that have been in force during this connection
    Rules _held;
    // If the user has asked to connect, the "Only VPN" rules that will still be
    // held once that connection is established
    nullable_t<Rules> _afterReconnect;
    Rules _effective;
};

#endif
