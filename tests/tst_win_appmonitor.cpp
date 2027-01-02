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

#include <kapps_net/src/win/win_appmonitor.h>
#include <kapps_net/src/win/win_crypt.h>
#include <kapps_core/src/win/win_wait.h>
#include "tests/src/win/fakeetw.h"
#include <fwpmu.h>
#include <TlHelp32.h>
#include <wincrypt.h>
#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <mutex>

using kapps::net::AppIdKey;
using kapps::net::AppIdSet;
using kapps::net::WinAppMonitor;
using kapps::net::CalloutControl;
using kapps::net::WinSplitTunnelTracker;
using wintest::FakeEtw;
using wintest::ImportHook;
using wintest::ProcessEvent;
using wintest::TestProcess;

namespace
{
    bool contains(const AppIdSet &ids, const std::wstring &path)
    {
        AppIdKey expected{path};
        return std::any_of(ids.begin(), ids.end(),
            [&](const auto &pAppId){return pAppId && *pAppId == expected;});
    }

    // Whether a process is listed (once) with this rule
    bool listed(const std::vector<CalloutControl::Process> &processes,
                const TestProcess &process, const std::wstring &ruleExe)
    {
        const FILETIME created = process.createTime();
        const UINT64 createTime{(static_cast<UINT64>(created.dwHighDateTime) << 32) |
                                created.dwLowDateTime};
        return std::count_if(processes.begin(), processes.end(), [&](const auto &listed)
            {
                return listed.pid == process.pid() && listed.createTime == createTime &&
                    listed.ruleExe == ruleExe;
            }) == 1;
    }

    void created(WinSplitTunnelTracker &tracker, const TestProcess &process,
                 const TestProcess &parent)
    {
        tracker.processCreated(process.open(), process.pid(), parent.open(), parent.pid());
    }

    // Collects everything that's logged while it exists
    class LogCapture
    {
    public:
        LogCapture() {text().clear(); _previous = qInstallMessageHandler(&write);}
        ~LogCapture() {qInstallMessageHandler(_previous);}
        bool contains(const std::wstring &value) const
        {
            std::lock_guard<std::mutex> lock{mutex()};
            return text().contains(QString::fromStdWString(value), Qt::CaseInsensitive);
        }

    private:
        static std::mutex &mutex() {static std::mutex value; return value;}
        static QString &text() {static QString value; return value;}
        static void write(QtMsgType, const QMessageLogContext &, const QString &message)
        {
            std::lock_guard<std::mutex> lock{mutex()};
            text() += message + '\n';
        }
        QtMessageHandler _previous;
    };

    // Replaces CreateToolhelp32Snapshot() with one that waits, like a very slow
    // scan of the running processes.
    struct SlowScan
    {
        SlowScan() : _hook{"CreateToolhelp32Snapshot", reinterpret_cast<void*>(&snapshot)}
        {
            ::ResetEvent(resume());
            started() = false;
        }
        ~SlowScan() {::SetEvent(resume());}

        static HANDLE resume() {static HANDLE event{::CreateEventW(nullptr, TRUE, TRUE, nullptr)}; return event;}
        static std::atomic<bool> &started() {static std::atomic<bool> value; return value;}
        static HANDLE WINAPI snapshot(DWORD, DWORD)
        {
            started() = true;
            // (Don't block forever if the scan is on the test's own thread)
            ::WaitForSingleObject(resume(), 5000);
            ::SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }

        ImportHook _hook;
    };

    // Replaces OpenProcess() so one process can't be opened
    struct DenyOpen
    {
        explicit DenyOpen(DWORD pid)
            : _hook{"OpenProcess", reinterpret_cast<void*>(&openProcess)}
        {
            deniedPid() = pid;
        }
        static std::atomic<DWORD> &deniedPid() {static std::atomic<DWORD> value; return value;}
        static HANDLE WINAPI openProcess(DWORD access, BOOL inherit, DWORD pid)
        {
            if(pid == deniedPid())
            {
                ::SetLastError(ERROR_ACCESS_DENIED);
                return nullptr;
            }
            static auto pReal = reinterpret_cast<decltype(&::OpenProcess)>(
                ::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "OpenProcess"));
            return pReal(access, inherit, pid);
        }

        ImportHook _hook;
    };

    // Counts scans of the running processes
    struct CountScans
    {
        CountScans() : _hook{"CreateToolhelp32Snapshot", reinterpret_cast<void*>(&snapshot)} {count() = 0;}
        static std::atomic<int> &count() {static std::atomic<int> value; return value;}
        static HANDLE WINAPI snapshot(DWORD flags, DWORD pid)
        {
            static auto pReal = reinterpret_cast<decltype(&::CreateToolhelp32Snapshot)>(
                ::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "CreateToolhelp32Snapshot"));
            HANDLE result = pReal(flags, pid);
            ++count();
            return result;
        }

        ImportHook _hook;
    };

    bool canOpen(DWORD pid)
    {
        return bool(WinHandle{::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)});
    }

    DWORD WINAPI failGetAppId(PCWSTR, FWP_BYTE_BLOB **)
    {
        return ERROR_FILE_NOT_FOUND;
    }

    std::atomic<int> certsFound, certsFreed;
    PCCERT_CONTEXT WINAPI countCertFind(HCERTSTORE store, DWORD encoding, DWORD flags,
                                        DWORD type, const void *pParam, PCCERT_CONTEXT pPrev)
    {
        // (GetProcAddress() isn't affected by ImportHook)
        static auto pReal = reinterpret_cast<decltype(&::CertFindCertificateInStore)>(
            ::GetProcAddress(::GetModuleHandleW(L"crypt32.dll"), "CertFindCertificateInStore"));
        PCCERT_CONTEXT pContext = pReal(store, encoding, flags, type, pParam, pPrev);
        if(pContext)
            ++certsFound;
        return pContext;
    }
    BOOL WINAPI countCertFree(PCCERT_CONTEXT pContext)
    {
        static auto pReal = reinterpret_cast<decltype(&::CertFreeCertificateContext)>(
            ::GetProcAddress(::GetModuleHandleW(L"crypt32.dll"), "CertFreeCertificateContext"));
        ++certsFreed;
        return pReal(pContext);
    }

    std::atomic<int> wmiFailures;
    HRESULT WINAPI failProxyBlanket(IUnknown *, DWORD, DWORD, OLECHAR *, DWORD, DWORD,
                                    RPC_AUTH_IDENTITY_HANDLE, DWORD)
    {
        ++wmiFailures;
        return E_FAIL;
    }
}

class tst_win_appmonitor : public QObject
{
    Q_OBJECT

private:
    wintest::SignedApps _apps;
    std::wstring _launcher, _helper, _unrelated;

private slots:
    void initTestCase()
    {
        // The daemon's main thread is a single-threaded apartment
        QVERIFY(SUCCEEDED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
        if(!_apps.init())
            QSKIP("No Windows program with an embedded signature was found");
        _launcher = _apps.create(L"launcher.exe");
        _helper = _apps.create(L"helper.exe");
        _unrelated = _apps.create(L"unrelated.exe");
    }

    // A helper whose launcher has exited can't be found by looking at the
    // running processes, so it has to be remembered.
    void helperIsKeptWhenRulesReturn()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        QVERIFY(tracker.setSplitTunnelRules({}, {_launcher}));
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        launcher.end();
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _helper));

        tracker.setSplitTunnelRules({}, {});
        QVERIFY(tracker.getVpnOnlyAppIds().empty());

        tracker.setSplitTunnelRules({}, {_launcher});
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _helper));
        // It still has to be removed when it exits
        helper.end();
        QTRY_VERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
    }

    // Remembered processes only apply to the rule that they came from, and only
    // while they're running
    void otherHelpersAreNotRestored()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        tracker.setSplitTunnelRules({}, {});

        tracker.setSplitTunnelRules({}, {_unrelated});
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
        tracker.setSplitTunnelRules({_launcher}, {});
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
        tracker.setSplitTunnelRules({}, {});

        helper.end();
        tracker.setSplitTunnelRules({}, {_launcher});
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
    }

    // Rules can be turned off and on again any number of times.  The helper has
    // to be back as soon as the rules are, not when the scan finishes.
    void helperIsKeptEachTimeRulesReturn()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        launcher.end();
        for(int i=0; i<2; ++i)
        {
            tracker.setSplitTunnelRules({}, {});
            QVERIFY(tracker.getVpnOnlyAppIds().empty());
            tracker.setSplitTunnelRules({}, {_launcher});
            QVERIFY(contains(tracker.getVpnOnlyAppIds(), _helper));
        }
    }

    // If a helper exits while there are no rules, another program can get its
    // process ID
    void reusedProcessIdIsNotRestored()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        tracker.setSplitTunnelRules({}, {});
        helper.end();

        TestProcess other{_unrelated, &self};
        tracker.setSplitTunnelRules({}, {_launcher});
        tracker.processCreated(other.open(), helper.pid(), self.open(), self.pid());
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _launcher));
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _unrelated));
    }

    // The callout driver has to be told about processes that it didn't see start
    void vpnOnlyProcessesAreListed()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        TestProcess excluded{_unrelated};
        tracker.setSplitTunnelRules({_unrelated}, {_launcher});
        QVERIFY(tracker.getVpnOnlyProcesses().empty());
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        created(tracker, excluded, launcher);

        auto processes = tracker.getVpnOnlyProcesses();
        QCOMPARE(processes.size(), std::size_t{2});
        QVERIFY(listed(processes, launcher, _launcher));
        QVERIFY(listed(processes, helper, _launcher));

        // Only the ones that are running
        helper.end();
        QTRY_COMPARE(tracker.getVpnOnlyProcesses().size(), std::size_t{1});
        QVERIFY(listed(tracker.getVpnOnlyProcesses(), launcher, _launcher));
    }

    // A held "Only VPN" rule and a new "Bypass VPN" rule can refer to the same
    // app with different paths
    void appWithBothRulesIsVpnOnly()
    {
        WinSplitTunnelTracker tracker;
        std::wstring otherPath{L"\\\\?\\" + _launcher};
        tracker.setSplitTunnelRules({otherPath, _unrelated}, {_launcher});
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _launcher));
        QVERIFY(!contains(tracker.getExcludedAppIds(), _launcher));
        QVERIFY(contains(tracker.getExcludedAppIds(), _unrelated));

        tracker.setSplitTunnelRules({otherPath, _unrelated}, {});
        QVERIFY(contains(tracker.getExcludedAppIds(), _launcher));
    }

    void vpnOnlyProcessesAreListedWhenRulesReturn()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        launcher.end();
        tracker.setSplitTunnelRules({}, {});
        QVERIFY(tracker.getVpnOnlyProcesses().empty());

        tracker.setSplitTunnelRules({}, {_launcher});
        QVERIFY(listed(tracker.getVpnOnlyProcesses(), helper, _launcher));
    }

    void addedVpnOnlyProcessesAreReported()
    {
        WinSplitTunnelTracker tracker;
        std::vector<CalloutControl::Process> added;
        tracker.vpnOnlyProcessAdded = [&](const auto &process){added.push_back(process);};
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        TestProcess excluded{_unrelated};
        tracker.setSplitTunnelRules({_unrelated}, {_launcher});
        created(tracker, launcher, self);
        QCOMPARE(added.size(), std::size_t{1});
        QVERIFY(listed(added, launcher, _launcher));
        created(tracker, helper, launcher);
        created(tracker, excluded, launcher);
        QCOMPARE(added.size(), std::size_t{2});
        QVERIFY(listed(added, helper, _launcher));
    }

    // The launcher is only found as the helper's parent
    void lateParentIsReported()
    {
        WinSplitTunnelTracker tracker;
        std::vector<CalloutControl::Process> added;
        tracker.vpnOnlyProcessAdded = [&](const auto &process){added.push_back(process);};
        TestProcess launcher{_launcher}, other{_unrelated, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, other, launcher);
        // The launcher is found first, which makes the other process its helper
        // (they have the same signer)
        QCOMPARE(added.size(), std::size_t{2});
        QCOMPARE(added[0].pid, launcher.pid());
        QVERIFY(listed(added, launcher, _launcher));
        QVERIFY(listed(added, other, _launcher));
    }

    // Found by checking the running processes
    void monitorReportsVpnOnlyProcesses()
    {
        FakeEtw etw;
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        WinAppMonitor monitor;
        std::mutex mutex;
        std::vector<CalloutControl::Process> added;
        monitor.vpnOnlyProcessAdded = [&](const auto &process)
        {
            std::lock_guard<std::mutex> lock{mutex};
            added.push_back(process);
        };
        monitor.setSplitTunnelRules({}, {_launcher});
        const auto reported = [&](const TestProcess &process)
        {
            std::lock_guard<std::mutex> lock{mutex};
            return listed(added, process, _launcher);
        };
        QTRY_VERIFY(reported(launcher));
        QTRY_VERIFY(reported(helper));
    }

    // The same app can have another path, the listed one has to be in the rules
    void listedProcessHasCurrentRule()
    {
        WinSplitTunnelTracker tracker;
        TestProcess launcher{_launcher}, self{_unrelated};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);

        const std::wstring otherPath{L"\\\\?\\" + _launcher};
        tracker.setSplitTunnelRules({}, {otherPath});
        QVERIFY(listed(tracker.getVpnOnlyProcesses(), launcher, otherPath));
    }

    // WinSingleWait can't be destroyed while its callback is still using it
    void waitIsDestroyedAfterCallback()
    {
        WinHandle event{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        auto pStarted = std::make_shared<std::atomic<bool>>(false);
        auto pFinished = std::make_shared<std::atomic<bool>>(false);
        std::unique_ptr<kapps::core::WinSingleWait> pWait{new kapps::core::WinSingleWait{
            event.get(), [pStarted, pFinished](HANDLE)
            {
                // Copy these, in case the callback is destroyed too early
                auto pStartedCopy = pStarted, pFinishedCopy = pFinished;
                *pStartedCopy = true;
                ::Sleep(300);
                *pFinishedCopy = true;
            }, true}};
        ::SetEvent(event.get());
        QTRY_VERIFY(*pStarted);
        pWait.reset();
        QVERIFY(*pFinished);
    }

    // Removing rules can't wait for a callback, the callback could be waiting
    // for the same thread
    void rulesCanBeRemovedDuringExitCallback()
    {
        WinHandle resume{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        std::atomic<bool> block{false}, blocked{false};
        WinSplitTunnelTracker tracker;
        const DWORD testThread{::GetCurrentThreadId()};
        tracker.appIdsChanged = [&]
        {
            if(block && ::GetCurrentThreadId() != testThread)
            {
                blocked = true;
                ::WaitForSingleObject(resume.get(), 5000);
            }
        };
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        block = true;
        helper.end();
        QTRY_VERIFY(blocked);

        QElapsedTimer timer;
        timer.start();
        tracker.setSplitTunnelRules({}, {});
        const auto elapsed = timer.elapsed();
        ::SetEvent(resume.get());
        QVERIFY2(elapsed < 2000, qPrintable(QString::number(elapsed)));
    }

    // Processes exit while rules are changed and trackers are destroyed
    void processesExitWhileRulesChange()
    {
        for(int i=0; i<40; ++i)
        {
            WinSplitTunnelTracker tracker;
            TestProcess self{_unrelated};
            std::vector<std::unique_ptr<TestProcess>> processes;
            tracker.setSplitTunnelRules({}, {_launcher});
            for(int j=0; j<8; ++j)
            {
                processes.emplace_back(new TestProcess{_launcher});
                created(tracker, *processes.back(), self);
            }
            auto ended = std::async(std::launch::async, [&]{processes.clear();});
            if(i % 2)
            {
                tracker.setSplitTunnelRules({}, {});
                tracker.setSplitTunnelRules({}, {_launcher});
                ended.wait();
                QTRY_COMPARE(tracker.getVpnOnlyAppIds().size(), std::size_t{1});
            }
            // Otherwise, destroy the tracker while they're exiting
        }
    }

    // The scan can take a while, the daemon's main thread can't wait for it
    void rulesDoNotWaitForScan()
    {
        WinAppMonitor monitor;
        SlowScan scan;
        QElapsedTimer timer;
        timer.start();
        monitor.setSplitTunnelRules({}, {_launcher});
        const auto onTime = timer.restart();
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), _launcher));
        QTRY_VERIFY_WITH_TIMEOUT(SlowScan::started(), 20000);
        timer.restart();
        monitor.setSplitTunnelRules({}, {});
        const auto offTime = timer.elapsed();
        QVERIFY2(onTime < 2000, qPrintable(QString::number(onTime)));
        QVERIFY2(offTime < 2000, qPrintable(QString::number(offTime)));
    }

    // End to end: a helper that's already running is found, and so is one that's
    // started later
    void monitorFindsHelpers()
    {
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        const std::wstring laterHelper{_apps.create(L"laterhelper.exe")};
        std::atomic<int> changes{0};
        WinAppMonitor monitor;
        monitor.appIdsChanged = [&]{++changes;};
        for(int i=0; i<3; ++i)
        {
            monitor.setSplitTunnelRules({}, {_launcher});
            QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _helper), 20000);
            changes = 0;
            TestProcess later{laterHelper, &launcher};
            QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), laterHelper), 20000);
            QVERIFY(changes > 0);
            later.end();
            QTRY_VERIFY(!contains(monitor.getVpnOnlyAppIds(), laterHelper));
            monitor.setSplitTunnelRules({}, {});
            QVERIFY(monitor.getVpnOnlyAppIds().empty());
        }
    }

    // If rules change before the scan is finished, it has to be done again
    void interruptedScanIsRepeated()
    {
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        WinAppMonitor monitor;
        {
            SlowScan scan;
            auto changed = std::async(std::launch::async, [&]
            {
                while(!SlowScan::started())
                    ::Sleep(5);
                ::SetEvent(SlowScan::resume());
            });
            monitor.setSplitTunnelRules({}, {_launcher});
            QTRY_VERIFY_WITH_TIMEOUT(SlowScan::started(), 20000);
        }
        // The first scan failed
        monitor.setSplitTunnelRules({}, {_launcher, _unrelated});
        QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _helper), 20000);
    }

    // An error while scanning (such as running out of memory) can't end the daemon
    void scanErrorIsHandled()
    {
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        const DWORD testThread{::GetCurrentThreadId()};
        std::atomic<int> errors{0};
        WinAppMonitor monitor;
        monitor.appIdsChanged = [&]
        {
            if(::GetCurrentThreadId() != testThread && errors++ == 0)
                throw std::bad_alloc{};
        };
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY_WITH_TIMEOUT(errors > 0, 20000);
        // The scan is done again
        monitor.setSplitTunnelRules({}, {_launcher, _unrelated});
        QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _helper), 20000);
    }

    // Users send logs to support, they shouldn't list everything that was run
    void unrelatedProgramsAreNotLogged()
    {
        WinSplitTunnelTracker tracker;
        tracker.setSplitTunnelRules({}, {_launcher});
        TestProcess parent{_helper}, unrelated{_unrelated, &parent};
        LogCapture log;
        created(tracker, unrelated, parent);
        {
            // Such as for a program that was deleted
            ImportHook fail{"FwpmGetAppIdFromFileName0", reinterpret_cast<void*>(&failGetAppId)};
            created(tracker, unrelated, parent);
        }
        QVERIFY(log.contains(L"Can't get app ID"));
        QVERIFY(!log.contains(L"unrelated.exe"));
        QVERIFY(!log.contains(L"helper.exe"));
    }

    // The process trace reports processes that have exited already
    void traceFindsHelperOfExitedLauncher()
    {
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        ProcessEvent launcherStart{launcher}, launcherExit{launcher, false};
        ProcessEvent helperExit{helper, false};
        launcher.end();
        QVERIFY(etw.deliver(launcherStart));
        QVERIFY(etw.deliver({helper}));
        QVERIFY(etw.deliver(launcherExit));
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), _helper));
        helper.end();
        QVERIFY(etw.deliver(helperExit));
        QVERIFY(!contains(monitor.getVpnOnlyAppIds(), _helper));
    }

    // Losing events can't affect other events that are still waiting
    void helperIsFoundAfterLostEvents_data()
    {
        QTest::addColumn<bool>("exited");
        QTest::newRow("parent exited") << true;
        QTest::newRow("parent can't be opened") << false;
    }
    void helperIsFoundAfterLostEvents()
    {
        QFETCH(bool, exited);
        const std::wstring middle{_apps.create(L"middle.exe")};
        const std::wstring second{_apps.create(L"second.exe")};
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, parent{middle, &launcher};
        TestProcess secondParent{second, &parent}, helper{_helper, &secondParent};
        DenyOpen deny{parent.pid()};
        ProcessEvent parentStart{parent}, secondStart{secondParent};
        if(exited)
            parent.end();
        secondParent.end(); // The scan can't find the helper without this process
        QVERIFY(etw.deliver({launcher}));
        QVERIFY(etw.deliver(parentStart));
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), middle));
        ++etw._lost;
        QTRY_VERIFY(scans.count() > 1);
        // Handled when the scan has finished
        QVERIFY(etw.deliver(secondStart));
        QVERIFY(etw.deliver({helper}));
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), _helper));
    }

    // If events were lost, a program can't be listed forever
    void exitedProgramsAreRemovedAfterLostEvents_data()
    {
        QTest::addColumn<bool>("startDelayed");
        QTest::newRow("start handled before the scan") << false;
        QTest::newRow("start handled after the scan") << true;
    }
    void exitedProgramsAreRemovedAfterLostEvents()
    {
        QFETCH(bool, startDelayed);
        const std::wstring middle{_apps.create(L"middle.exe")};
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, parent{middle, &launcher}, helper{_helper, &launcher};
        ProcessEvent parentStart{parent};
        const DWORD parentPid{parent.pid()};
        parent.end();
        QVERIFY(etw.deliver({launcher}));
        if(!startDelayed)
            QVERIFY(etw.deliver(parentStart));
        QVERIFY(etw.deliver({helper}));
        // Both exit events are lost
        helper.end();
        ++etw._lost;
        QTRY_VERIFY(scans.count() > 1);
        if(startDelayed)
        {
            // The monitor can't open it, so it can't find out when it exited
            QTRY_VERIFY(!canOpen(parentPid));
            QVERIFY(etw.deliver(parentStart));
            QVERIFY(contains(monitor.getVpnOnlyAppIds(), middle));
        }
        // They're removed when processes start after the scan
        QVERIFY(QTest::qWaitFor([&]
        {
            TestProcess later{_unrelated};
            const bool delivered{etw.deliver({later})};
            const AppIdSet appIds{monitor.getVpnOnlyAppIds()};
            return delivered && !contains(appIds, middle) && !contains(appIds, _helper);
        }, 20000));
    }

    // A helper is remembered if split tunnel is turned off and on
    void traceKeepsHelperWhenRulesReturn()
    {
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        ProcessEvent launcherExit{launcher, false}, helperExit{helper, false};
        QVERIFY(etw.deliver({launcher}));
        QVERIFY(etw.deliver({helper}));
        launcher.end();
        QVERIFY(etw.deliver(launcherExit));
        for(int i=0; i<2; ++i)
        {
            monitor.setSplitTunnelRules({}, {});
            QTRY_VERIFY(!etw.active());
            QVERIFY(monitor.getVpnOnlyAppIds().empty());
            monitor.setSplitTunnelRules({}, {_launcher});
            QVERIFY(contains(monitor.getVpnOnlyAppIds(), _helper));
            QTRY_COMPARE(scans.count().load(), i+2);
        }
        helper.end();
        QVERIFY(etw.deliver(helperExit));
        QVERIFY(!contains(monitor.getVpnOnlyAppIds(), _helper));
    }

    // If the process trace stops working, WMI is used instead
    void monitorFallsBackToWmi_data()
    {
        QTest::addColumn<bool>("decode");
        QTest::newRow("session can't be restarted") << false;
        QTest::newRow("events can't be decoded") << true;
    }
    void monitorFallsBackToWmi()
    {
        QFETCH(bool, decode);
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher};
        if(decode)
        {
            etw._failDecode = true;
            etw.send(std::vector<ProcessEvent>(5, {launcher}));
        }
        else
        {
            etw._failStart = true;
            etw.endSession();
        }
        // Nothing else reports these
        QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _launcher) &&
                                 scans.count() > 1, 20000);
        TestProcess helper{_helper, &launcher};
        QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _helper), 20000);
        helper.end();
        QTRY_VERIFY(!contains(monitor.getVpnOnlyAppIds(), _helper));
        // The trace is tried again the next time
        etw._failStart = etw._failDecode = false;
        monitor.setSplitTunnelRules({}, {});
        QVERIFY(!etw.active());
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(etw.active());
    }

    // A program can exit while the trace isn't working.  It still has to be known
    // when looking for the programs that it started.
    void helperOfExitedProgramIsFoundAfterTraceFails()
    {
        const std::wstring middle{_apps.create(L"middle.exe")};
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, parent{middle, &launcher};
        QVERIFY(etw.deliver({launcher}));
        QVERIFY(etw.deliver({parent}));
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), middle));
        // Nothing reports these
        TestProcess helper{_helper, &parent};
        parent.end();
        etw._failStart = true;
        etw.endSession();
        QTRY_VERIFY_WITH_TIMEOUT(contains(monitor.getVpnOnlyAppIds(), _helper), 20000);
        QTRY_VERIFY(!contains(monitor.getVpnOnlyAppIds(), middle));
    }

    // If WMI doesn't work either, programs can be started while nothing is
    // monitored
    void helperIsFoundWhenMonitoringResumes()
    {
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        wmiFailures = 0;
        {
            ImportHook failWmi{"CoSetProxyBlanket", reinterpret_cast<void*>(&failProxyBlanket)};
            etw._failStart = true;
            etw.endSession();
            QTRY_VERIFY_WITH_TIMEOUT(wmiFailures > 0, 20000);
        }
        etw._failStart = false;
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        // Split tunnel stays on
        monitor.setSplitTunnelRules({}, {_launcher, _unrelated});
        QTRY_VERIFY(etw.active());
        QTRY_VERIFY(contains(monitor.getVpnOnlyAppIds(), _helper));
    }

    // Process IDs are reused, and the scan can find a process before an old exit
    // event for the same ID is handled
    void oldExitEventIsIgnored()
    {
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess launcher{_launcher}, helper{_helper, &launcher};
        ProcessEvent helperExit{helper, false}, oldExit{helper, false};
        oldExit._createTime = launcher.createTime();
        --oldExit._createTime.dwHighDateTime;
        QVERIFY(etw.deliver({launcher}));
        QVERIFY(etw.deliver({helper}));
        QVERIFY(etw.deliver(oldExit));
        QVERIFY(contains(monitor.getVpnOnlyAppIds(), _helper));
        QVERIFY(etw.deliver(helperExit));
        QVERIFY(!contains(monitor.getVpnOnlyAppIds(), _helper));
    }

    // The trace can be stopped before an exit event is handled
    void exitedProcessIsNotRemembered()
    {
        WinSplitTunnelTracker tracker;
        tracker.setExitEvents(true);
        TestProcess launcher{_launcher}, self{_unrelated}, helper{_helper, &launcher};
        tracker.setSplitTunnelRules({}, {_launcher});
        created(tracker, launcher, self);
        created(tracker, helper, launcher);
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _helper));
        helper.end();
        QTest::qWait(200);  // Nothing is changed until the exit event
        QVERIFY(contains(tracker.getVpnOnlyAppIds(), _helper));
        tracker.setSplitTunnelRules({}, {});
        tracker.setExitEvents(false);
        tracker.setSplitTunnelRules({}, {_launcher});
        QVERIFY(!contains(tracker.getVpnOnlyAppIds(), _helper));
    }

    void tracedProgramsAreNotLogged()
    {
        FakeEtw etw;
        CountScans scans;
        WinAppMonitor monitor;
        LogCapture log;
        monitor.setSplitTunnelRules({}, {_launcher});
        QTRY_VERIFY(scans.count() == 1);
        TestProcess parent{_helper}, unrelated{_unrelated, &parent};
        ProcessEvent start{unrelated};
        QVERIFY(etw.deliver({parent}));
        QVERIFY(etw.deliver({unrelated}));
        unrelated.end();
        QVERIFY(etw.deliver(start));
        QVERIFY(!log.contains(L"unrelated.exe"));
        QVERIFY(!log.contains(L"helper.exe"));
    }

    void certificatesAreFreed()
    {
        certsFound = certsFreed = 0;
        ImportHook find{"CertFindCertificateInStore", reinterpret_cast<void*>(&countCertFind)};
        std::unique_ptr<ImportHook> pFree;
        try
        {
            pFree.reset(new ImportHook{"CertFreeCertificateContext", reinterpret_cast<void*>(&countCertFree)});
        }
        catch(const std::exception &)
        {
            // Nothing in this executable frees certificates
        }
        QVERIFY(!kapps::net::winGetExecutableSigners(_launcher).empty());
        QVERIFY(certsFound > 0);
        QCOMPARE(certsFreed.load(), certsFound.load());
    }

    void unreadableSignatureIsNotUnsigned()
    {
        std::set<std::wstring> signers;
        QVERIFY(kapps::net::winGetExecutableSigners(_launcher, signers));
        QVERIFY(!signers.empty());
        // This test isn't signed
        wchar_t self[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, self, MAX_PATH);
        QVERIFY(kapps::net::winGetExecutableSigners(self, signers));
        QVERIFY(signers.empty());
        QVERIFY(!kapps::net::winGetExecutableSigners(_launcher + L".missing", signers));
    }
};

QTEST_GUILESS_MAIN(tst_win_appmonitor)
#include TEST_MOC
