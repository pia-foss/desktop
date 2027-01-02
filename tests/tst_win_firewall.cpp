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
                 UINT64 luid, const QHostAddress &address)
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
        if(condition.fieldKey != FWPM_CONDITION_IP_REMOTE_ADDRESS ||
           condition.matchType != FWP_MATCH_RANGE || value.type != FWP_RANGE_TYPE)
            return false;
        const FWP_VALUE &low{value.rangeValue->valueLow}, &high{value.rangeValue->valueHigh};
        if(address.protocol() == QAbstractSocket::IPv6Protocol)
        {
            const Q_IPV6ADDR bytes{address.toIPv6Address()};
            return low.type == FWP_BYTE_ARRAY16_TYPE && high.type == FWP_BYTE_ARRAY16_TYPE &&
                std::memcmp(low.byteArray16->byteArray16, bytes.c, 16) <= 0 &&
                std::memcmp(bytes.c, high.byteArray16->byteArray16, 16) <= 0;
        }
        return low.type == FWP_UINT32 && high.type == FWP_UINT32 &&
            low.uint32 <= address.toIPv4Address() && address.toIPv4Address() <= high.uint32;
    }

    // Evaluate conditions like WFP: conditions on the same field are OR'd, then
    // the fields are AND'd.
    bool applies(const FWPM_FILTER &filter, const AppIdKey &appId, UINT64 luid,
                 const char *pAddress)
    {
        const QHostAddress address{pAddress};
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
    const GUID _callout{1}, _context{2};

    // These filters apply to every process.  If the driver isn't loaded, they
    // must neither block the whole system nor permit anything that the other
    // rules block.
    void verifyRestrictedFilter(const FWPM_FILTER &filter)
    {
        QVERIFY(filter.subLayerKey == g_wfpProtectSublayer.subLayerKey);
        QVERIFY(filter.action.calloutKey == _callout);
        QCOMPARE(filter.action.type, FWP_ACTION_TYPE{FWP_ACTION_CALLOUT_UNKNOWN});
        QVERIFY(filter.flags & FWPM_FILTER_FLAG_PERSISTENT);
        QVERIFY(filter.flags & FWPM_FILTER_FLAG_PERMIT_IF_CALLOUT_UNREGISTERED);
        QVERIFY(!(filter.flags & FWPM_FILTER_FLAG_CLEAR_ACTION_RIGHT));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(!_app.empty());
        QVERIFY(!_otherApp.empty());
        // Normally set by FirewallEngine from the brand info
        g_wfpSublayer.subLayerKey = GUID{3};
        g_wfpProtectSublayer.subLayerKey = GUID{4};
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
        // The callout driver checks the same connections, for any app
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V4> anyOut{_callout, TunnelLuid};
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_INBOUND, FWP_IP_VERSION_V4> anyIn{_callout, TunnelLuid};
        QCOMPARE(applies(anyOut, _otherApp, OtherLuid, QTest::currentDataTag()), blocked);
        QCOMPARE(applies(anyIn, _otherApp, OtherLuid, QTest::currentDataTag()), blocked);
        QVERIFY(!applies(anyOut, _otherApp, TunnelLuid, QTest::currentDataTag()));
        QVERIFY(!applies(anyIn, _otherApp, TunnelLuid, QTest::currentDataTag()));
    }

    void restrictedIpv6IsChecked_data()
    {
        QTest::addColumn<bool>("checked");
        for(const char *pAddress : {"::2", "::ffff:1.1.1.1", "64:ff9b::101:101",
                "2000::", "2606:4700:4700::1111", "3fff::", "fbff:ffff::1",
                "fe00::", "fe7f:ffff::1", "fec0::", "feff:ffff::1"})
            QTest::newRow(pAddress) << true;
        for(const char *pAddress : {"::1", "fc00::", "fd12::1", "fdff:ffff::1",
                "fe80::", "fe80::1", "febf:ffff::1", "ff00::", "ff02::fb"})
            QTest::newRow(pAddress) << false;
    }
    void restrictedIpv6IsChecked()
    {
        QFETCH(bool, checked);
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V6> out{_callout, TunnelLuid};
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_INBOUND, FWP_IP_VERSION_V6> in{_callout, TunnelLuid};
        QCOMPARE(applies(out, _app, OtherLuid, QTest::currentDataTag()), checked);
        QCOMPARE(applies(in, _app, OtherLuid, QTest::currentDataTag()), checked);
    }

    void restrictedIsCheckedEverywhereWithoutTunnel()
    {
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V4> v4{_callout, 0};
        QVERIFY(applies(v4, _app, TunnelLuid, "1.1.1.1"));
        QVERIFY(!applies(v4, _app, TunnelLuid, "192.168.1.1"));
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V6> v6{_callout, 0};
        QVERIFY(applies(v6, _app, TunnelLuid, "2606:4700:4700::1111"));
    }

    void restrictedFiltersUseEachLayer()
    {
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V4> out4{_callout, TunnelLuid};
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_OUTBOUND, FWP_IP_VERSION_V6> out6{_callout, TunnelLuid};
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_INBOUND, FWP_IP_VERSION_V4> in4{_callout, TunnelLuid};
        RestrictedOutsideTunnelFilter<FWP_DIRECTION_INBOUND, FWP_IP_VERSION_V6> in6{_callout, TunnelLuid};
        RestrictedRedirectFilter redirect{_callout, FWPM_LAYER_ALE_BIND_REDIRECT_V4, _context};
        QVERIFY(out4.layerKey == FWPM_LAYER_ALE_AUTH_CONNECT_V4);
        QVERIFY(out6.layerKey == FWPM_LAYER_ALE_AUTH_CONNECT_V6);
        QVERIFY(in4.layerKey == FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V4);
        QVERIFY(in6.layerKey == FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V6);
        QVERIFY(redirect.layerKey == FWPM_LAYER_ALE_BIND_REDIRECT_V4);
        verifyRestrictedFilter(out4);
        verifyRestrictedFilter(out6);
        verifyRestrictedFilter(in4);
        verifyRestrictedFilter(in6);
        verifyRestrictedFilter(redirect);
    }

    void restrictedRedirectHasContext()
    {
        RestrictedRedirectFilter redirect{_callout, FWPM_LAYER_ALE_BIND_REDIRECT_V4, _context};
        QCOMPARE(redirect.numFilterConditions, UINT32{0});
        QVERIFY(redirect.flags & FWPM_FILTER_FLAG_HAS_PROVIDER_CONTEXT);
        QVERIFY(redirect.providerContextKey == _context);
    }

    // The filters for restricted processes are evaluated before the others, so
    // that the callouts see all connections
    void protectSublayerIsFirst()
    {
        QVERIFY(g_wfpProtectSublayer.weight > g_wfpSublayer.weight);
        QVERIFY(g_wfpProtectSublayer.flags & FWPM_SUBLAYER_FLAG_PERSISTENT);
        QVERIFY(g_wfpProtectSublayer.providerKey == g_wfpSublayer.providerKey);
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

    void incomingIpv6IsBlocked()
    {
        AppOutsideTunnelFilter<FWP_DIRECTION_INBOUND, FWP_IP_VERSION_V6> in{_app, TunnelLuid, 15};
        QVERIFY(in.layerKey == FWPM_LAYER_ALE_AUTH_RECV_ACCEPT_V6);
        QCOMPARE(in.action.type, FWP_ACTION_TYPE{FWP_ACTION_BLOCK});
        QVERIFY(applies(in, _app, OtherLuid, "2606:4700:4700::1111"));
        QVERIFY(!applies(in, _app, TunnelLuid, "2606:4700:4700::1111"));
        QVERIFY(!applies(in, _otherApp, OtherLuid, "2606:4700:4700::1111"));
        QVERIFY(!applies(in, _app, OtherLuid, "::1"));
        QVERIFY(!applies(in, _app, OtherLuid, "fe80::1"));
        QVERIFY(!applies(in, _app, OtherLuid, "fd12::1"));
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

    // ... or if the driver starts or stops tracking processes
    void newProcessProtectionIsDetected()
    {
        SplitTunnelFirewallParams before{}, after{};
        after._protectVpnOnlyProcesses = true;
        QVERIFY(!(before == after));
    }
};

QTEST_GUILESS_MAIN(tst_win_firewall)
#include TEST_MOC
