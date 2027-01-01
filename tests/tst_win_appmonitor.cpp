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
#include "tests/src/win/testprocess.h"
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
using kapps::net::WinSplitTunnelTracker;
using wintest::ImportHook;
using wintest::TestProcess;

namespace
{
    bool contains(const AppIdSet &ids, const std::wstring &path)
    {
        AppIdKey expected{path};
        return std::any_of(ids.begin(), ids.end(),
            [&](const auto &pAppId){return pAppId && *pAppId == expected;});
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
};

QTEST_GUILESS_MAIN(tst_win_appmonitor)
#include TEST_MOC
