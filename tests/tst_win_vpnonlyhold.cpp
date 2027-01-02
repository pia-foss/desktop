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
#include <QtTest>

#include <daemon/src/win/win_vpnonlyhold.h>

namespace
{
    using Rules = VpnOnlyHold::Rules;

    SplitTunnelRule only(const QString &path) {return {path, {}, QStringLiteral("include")};}
    SplitTunnelRule bypass(const QString &path) {return {path, {}, QStringLiteral("exclude")};}

    const SplitTunnelRule torrent{only(QStringLiteral("C:\\torrent.exe"))};
    const SplitTunnelRule chat{only(QStringLiteral("C:\\chat.exe"))};
    const SplitTunnelRule game{bypass(QStringLiteral("C:\\game.exe"))};

    // The VPN is connected with these rules
    VpnOnlyHold connectedWith(const Rules &rules)
    {
        VpnOnlyHold hold;
        hold.update(false, true, rules);
        hold.userConnecting();
        hold.update(true, true, rules);
        hold.connected();
        return hold;
    }
}

class tst_win_vpnonlyhold : public QObject
{
    Q_OBJECT

private slots:
    void rulesApplyUnchanged()
    {
        auto hold = connectedWith({torrent, game});
        QCOMPARE(hold.effectiveRules(), (Rules{torrent, game}));
        QVERIFY(hold.hasVpnOnlyRules());
        QVERIFY(!hold.reconnectNeeded());
    }

    void changesApplyImmediatelyWhenVpnIsOff()
    {
        VpnOnlyHold hold;
        hold.update(false, true, {torrent});
        hold.update(false, false, {torrent});
        QCOMPARE(hold.effectiveRules(), Rules{});
        QVERIFY(!hold.hasVpnOnlyRules());
        QVERIFY(!hold.reconnectNeeded());
    }

    void turningSplitTunnelOffHoldsVpnOnlyApps()
    {
        auto hold = connectedWith({torrent, game});
        hold.update(true, false, {torrent, game});
        // The "Bypass VPN" app goes back to the VPN right away
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(hold.hasVpnOnlyRules());
        QVERIFY(hold.reconnectNeeded());
    }

    void removingAnAppHoldsIt()
    {
        auto hold = connectedWith({torrent, chat});
        hold.update(true, true, {chat});
        QVERIFY(hold.effectiveRules().contains(torrent));
        QVERIFY(hold.effectiveRules().contains(chat));
        QCOMPARE(hold.effectiveRules().size(), 2);
        QVERIFY(hold.reconnectNeeded());
    }

    void changingAnAppToBypassHoldsIt()
    {
        auto hold = connectedWith({torrent});
        // Windows paths aren't case-sensitive
        hold.update(true, true, {bypass(torrent.path().toUpper())});
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(hold.reconnectNeeded());
    }

    void addedAppAppliesImmediatelyAndIsHeld()
    {
        auto hold = connectedWith({});
        hold.update(true, true, {torrent});
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(!hold.reconnectNeeded());
        hold.update(true, true, {});
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(hold.reconnectNeeded());
    }

    void undoingTheChangeClearsReconnectNeeded()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, false, {torrent});
        QVERIFY(hold.reconnectNeeded());
        hold.update(true, true, {torrent});
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(!hold.reconnectNeeded());
    }

    void disconnectingReleases()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, false, {torrent});
        QVERIFY(hold.hasVpnOnlyRules());
        hold.update(false, false, {torrent});
        QCOMPARE(hold.effectiveRules(), Rules{});
        QVERIFY(!hold.hasVpnOnlyRules());
        QVERIFY(!hold.reconnectNeeded());
    }

    // The old rules stay until the new connection is up, but there's nothing
    // more for the user to do.
    void reconnectingReleasesOnceConnected()
    {
        auto hold = connectedWith({torrent, chat});
        hold.update(true, true, {chat});
        hold.userConnecting();
        QVERIFY(hold.effectiveRules().contains(torrent));
        QVERIFY(!hold.reconnectNeeded());
        hold.connected();
        QCOMPARE(hold.effectiveRules(), Rules{chat});
        QVERIFY(!hold.reconnectNeeded());
    }

    void automaticReconnectDoesNotRelease()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, false, {torrent});
        hold.connected();
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
        QVERIFY(hold.reconnectNeeded());
    }

    void changeDuringReconnectIsHeld()
    {
        auto hold = connectedWith({torrent, chat});
        hold.update(true, true, {chat});
        hold.userConnecting();
        // This change came after the reconnect started
        hold.update(true, true, {});
        QVERIFY(hold.reconnectNeeded());
        hold.connected();
        QCOMPARE(hold.effectiveRules(), Rules{chat});
        QVERIFY(hold.reconnectNeeded());
    }

    void appAddedDuringReconnectIsKept()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, true, {});
        hold.userConnecting();
        hold.update(true, true, {chat});
        hold.connected();
        QCOMPARE(hold.effectiveRules(), Rules{chat});
        QVERIFY(!hold.reconnectNeeded());
    }

    // A release belongs to one reconnect.  It can't be used up later by a
    // change that the user made after that.
    void disconnectingCancelsPendingRelease()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, false, {torrent});
        hold.userConnecting();
        hold.update(false, false, {torrent});
        hold.update(true, true, {torrent});
        hold.connected();
        QCOMPARE(hold.effectiveRules(), Rules{torrent});
    }

    // The callout driver follows the apps' processes even when nothing is
    // enforced, so it knows them all once split tunnel is turned on.
    void rulesAreTrackedWhileSplitTunnelIsOff()
    {
        VpnOnlyHold hold;
        hold.update(false, false, {torrent, game});
        QCOMPARE(hold.effectiveRules(), Rules{});
        QCOMPARE(hold.trackedRules(), (Rules{torrent, game}));
    }

    void trackedRulesAreTheEffectiveRules()
    {
        auto hold = connectedWith({torrent, game});
        QCOMPARE(hold.trackedRules(), (Rules{torrent, game}));
    }

    void heldRulesAreTracked()
    {
        auto hold = connectedWith({torrent});
        hold.update(true, false, {chat});
        QCOMPARE(hold.trackedRules().size(), 2);
        QVERIFY(hold.trackedRules().contains(torrent));
        QVERIFY(hold.trackedRules().contains(chat));
        // Released by the reconnect
        hold.userConnecting();
        hold.connected();
        QCOMPARE(hold.trackedRules(), Rules{chat});
    }

    void removedRulesAreNotTrackedWhenVpnIsOff()
    {
        VpnOnlyHold hold;
        hold.update(false, true, {torrent, chat});
        hold.update(false, true, {chat});
        QCOMPARE(hold.trackedRules(), Rules{chat});
    }
};

QTEST_GUILESS_MAIN(tst_win_vpnonlyhold)
#include TEST_MOC
