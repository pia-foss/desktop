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
#line SOURCE_FILE("win/win_vpnonlyhold.cpp")

#include "win_vpnonlyhold.h"

#include <algorithm>

namespace
{
    bool isVpnOnly(const SplitTunnelRule &rule)
    {
        return rule.mode() == QStringLiteral("include");
    }

    void addMissing(VpnOnlyHold::Rules &rules, const VpnOnlyHold::Rules &added)
    {
        for(const auto &rule : added)
        {
            if(!rules.contains(rule))
                rules.push_back(rule);
        }
    }
}

void VpnOnlyHold::update(bool vpnEnabled, bool splitTunnelEnabled,
                         const Rules &rules)
{
    _settings = rules;
    _current = splitTunnelEnabled ? rules : Rules{};

    if(!vpnEnabled)
    {
        _held.clear();
        _afterReconnect.clear();
    }
    else
    {
        addMissing(_held, currentVpnOnly());
        if(_afterReconnect)
            addMissing(*_afterReconnect, currentVpnOnly());
    }

    updateEffective();
}

void VpnOnlyHold::userConnecting()
{
    _afterReconnect = currentVpnOnly();
}

void VpnOnlyHold::connected()
{
    if(!_afterReconnect)
        return; // The user didn't ask for this connection, keep holding

    _held = *_afterReconnect;
    _afterReconnect.clear();
    updateEffective();
}

auto VpnOnlyHold::trackedRules() const -> Rules
{
    Rules tracked{_effective};
    addMissing(tracked, _settings);
    return tracked;
}

bool VpnOnlyHold::hasVpnOnlyRules() const
{
    return std::any_of(_effective.begin(), _effective.end(), isVpnOnly);
}

bool VpnOnlyHold::reconnectNeeded() const
{
    const Rules &remaining = _afterReconnect ? *_afterReconnect : _held;
    return std::any_of(remaining.begin(), remaining.end(),
        [this](const SplitTunnelRule &rule){return !_current.contains(rule);});
}

auto VpnOnlyHold::currentVpnOnly() const -> Rules
{
    Rules vpnOnly;
    std::copy_if(_current.begin(), _current.end(), std::back_inserter(vpnOnly),
                 isVpnOnly);
    return vpnOnly;
}

void VpnOnlyHold::updateEffective()
{
    _effective.clear();
    for(const auto &rule : _current)
    {
        // If the app was "Only VPN" before, that's still in force
        bool held = !isVpnOnly(rule) && std::any_of(_held.begin(), _held.end(),
            [&rule](const SplitTunnelRule &heldRule)
            {
                return heldRule.path().compare(rule.path(), Qt::CaseInsensitive) == 0;
            });
        if(!held)
            _effective.push_back(rule);
    }
    addMissing(_effective, _held);
}
