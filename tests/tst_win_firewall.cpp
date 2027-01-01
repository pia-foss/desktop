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

#include <kapps_core/src/winapi.h>
#include <kapps_net/src/win/appidkey.h>
#include <kapps_net/src/win/wfp_firewall.h>
#include <kapps_net/src/win/win_firewall.h>

using namespace kapps::net;

namespace
{
    enum : UINT64 {TunnelLuid = 0x35000000000000, OtherLuid = 0x6000000000000};

    bool matches(const FWPM_FILTER_CONDITION &condition, const AppIdKey &appId,
                 UINT64 luid, UINT32 address)
    {
        const auto &value = condition.conditionValue;
        if(condition.fieldKey == FWPM_CONDITION_ALE_APP_ID)
        {
            const FWP_BYTE_BLOB &expected{*appId.data()};
            return condition.matchType == FWP_MATCH_EQUAL &&
                value.type == FWP_BYTE_BLOB_TYPE &&
                value.byteBlob->size == expected.size &&
                std::equal(expected.data, expected.data + expected.size, value.byteBlob->data);
        }
        if(condition.fieldKey == FWPM_CONDITION_IP_LOCAL_INTERFACE)
        {
            return condition.matchType == FWP_MATCH_NOT_EQUAL &&
                value.type == FWP_UINT64 && *value.uint64 != luid;
        }
        return condition.fieldKey == FWPM_CONDITION_IP_REMOTE_ADDRESS &&
            condition.matchType == FWP_MATCH_RANGE && value.type == FWP_RANGE_TYPE &&
            value.rangeValue->valueLow.type == FWP_UINT32 &&
            value.rangeValue->valueHigh.type == FWP_UINT32 &&
            value.rangeValue->valueLow.uint32 <= address &&
            address <= value.rangeValue->valueHigh.uint32;
    }

    // Evaluate conditions like WFP: conditions on the same field are OR'd, then
    // the fields are AND'd.
    bool applies(const FWPM_FILTER &filter, const AppIdKey &appId, UINT64 luid,
                 const char *pAddress)
    {
        const UINT32 address{QHostAddress{pAddress}.toIPv4Address()};
        for(UINT32 i=0; i<filter.numFilterConditions; ++i)
        {
            bool anyMatch{false};
            for(UINT32 j=0; j<filter.numFilterConditions; ++j)
            {
                if(filter.filterCondition[j].fieldKey == filter.filterCondition[i].fieldKey)
                    anyMatch = anyMatch || matches(filter.filterCondition[j], appId, luid, address);
            }
            if(!anyMatch)
                return false;
        }
        return true;
    }
}

class tst_win_firewall : public QObject
{
    Q_OBJECT

private:
    // These have to be programs that exist to get an app ID
    AppIdKey _app{L"C:\\Windows\\System32\\cmd.exe"};
    AppIdKey _otherApp{L"C:\\Windows\\System32\\notepad.exe"};

private slots:
    void initTestCase()
    {
        QVERIFY(!_app.empty());
        QVERIFY(!_otherApp.empty());
    }

    void appIsBlockedOutsideTunnel()
    {
        AppOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND> filter{_app, TunnelLuid, 15};
        QVERIFY(applies(filter, _app, OtherLuid, "1.1.1.1"));
        QVERIFY(!applies(filter, _app, TunnelLuid, "1.1.1.1"));
        QVERIFY(!applies(filter, _otherApp, OtherLuid, "1.1.1.1"));
    }

    void appIsBlockedEverywhereWithoutTunnel()
    {
        AppOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND> filter{_app, 0, 15};
        QVERIFY(applies(filter, _app, OtherLuid, "1.1.1.1"));
        QVERIFY(applies(filter, _app, TunnelLuid, "1.1.1.1"));
        QVERIFY(!applies(filter, _otherApp, OtherLuid, "1.1.1.1"));
        QVERIFY(!applies(filter, _app, OtherLuid, "192.168.1.1"));
    }

    // Loopback, LAN, multicast and broadcast addresses are left to other rules
    void onlyInternetAddressesAreBlocked_data()
    {
        QTest::addColumn<bool>("blocked");
        for(const char *pAddress : {"0.0.0.0", "9.255.255.255", "11.0.0.0",
                "126.255.255.255", "128.0.0.0", "169.253.255.255",
                "169.255.0.0", "172.15.255.255", "172.32.0.0",
                "192.167.255.255", "192.169.0.0", "223.255.255.255",
                "240.0.0.0", "255.255.255.254"})
            QTest::newRow(pAddress) << true;
        for(const char *pAddress : {"10.0.0.0", "10.255.255.255", "127.0.0.0",
                "127.255.255.255", "169.254.0.0", "169.254.255.255",
                "172.16.0.0", "172.31.255.255", "192.168.0.0",
                "192.168.255.255", "224.0.0.0", "239.255.255.255",
                "255.255.255.255"})
            QTest::newRow(pAddress) << false;
    }
    void onlyInternetAddressesAreBlocked()
    {
        QFETCH(bool, blocked);
        AppOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND> out{_app, TunnelLuid, 15};
        AppOutsideTunnelFilter<FWP_DIRECTION_INBOUND> in{_app, TunnelLuid, 15};
        QCOMPARE(applies(out, _app, OtherLuid, QTest::currentDataTag()), blocked);
        QCOMPARE(applies(in, _app, OtherLuid, QTest::currentDataTag()), blocked);
    }

    void bothDirectionsAreBlocked()
    {
        AppOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND> out{_app, TunnelLuid, 15};
        QVERIFY(out.layerKey == FWPM_LAYER_ALE_AUTH_CONNECT_V4);
        QCOMPARE(out.action.type, FWP_ACTION_TYPE{FWP_ACTION_BLOCK});
        QCOMPARE(out.weight.uint8, UINT8{15});
        AppOutsideTunnelFilter<FWP_DIRECTION_INBOUND> in{_app, TunnelLuid, 15};
        QVERIFY(in.layerKey == FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4);
        QCOMPARE(in.action.type, FWP_ACTION_TYPE{FWP_ACTION_BLOCK});
        QCOMPARE(in.weight.uint8, UINT8{15});
    }

    // The rules have to be created again if the tunnel's interface changes
    void newTunnelInterfaceIsDetected()
    {
        SplitTunnelFirewallParams before{}, after{};
        before._tunnelLuid = after._tunnelLuid = TunnelLuid;
        QVERIFY(before == after);
        after._tunnelLuid = OtherLuid;
        QVERIFY(!(before == after));
    }
};

QTEST_GUILESS_MAIN(tst_win_firewall)
#include TEST_MOC
