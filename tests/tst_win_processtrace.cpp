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

#include <kapps_net/src/win/win_processtrace.h>
#include "tests/src/win/fakeetw.h"
#include <process.h>
#include <atomic>
#include <future>
#include <memory>
#include <new>

using kapps::net::WinProcessTrace;
using wintest::FakeEtw;
using wintest::ImportHook;
using wintest::ProcessEvent;
using wintest::TestProcess;

namespace
{
    // Counts the callbacks from WinProcessTrace
    struct Counts
    {
        WinProcessTrace::Callbacks callbacks()
        {
            WinProcessTrace::Callbacks result{};
            result._processStarted = [this](const WinProcessTrace::ProcessStart &start)
            {
                _lastPid = start._pid;
                ++_started;
                if(_onStarted)
                    _onStarted();
            };
            result._processExited = [this](DWORD, const FILETIME &){++_exited;};
            result._eventsLost = [this]{++_lost;};
            return result;
        }

        std::atomic<int> _started{0}, _exited{0}, _lost{0};
        std::atomic<DWORD> _lastPid{0};
        std::function<void()> _onStarted;
    };

    // The thread to fail to create, counting from 1
    std::atomic<int> failThread{0};
    uintptr_t __cdecl beginThread(void *pSecurity, unsigned stackSize,
                                  _beginthreadex_proc_type pFunc, void *pArg,
                                  unsigned flags, unsigned *pId)
    {
        if(failThread > 0 && --failThread == 0)
        {
            errno = EAGAIN;
            return 0;
        }
        return ::_beginthreadex(pSecurity, stackSize, pFunc, pArg, flags, pId);
    }
}

class tst_win_processtrace : public QObject
{
    Q_OBJECT

private:
    // stop(), but don't wait forever if it doesn't work
    bool stops(WinProcessTrace &trace, FakeEtw &etw)
    {
        auto stopped = std::async(std::launch::async, [&]{trace.stop();});
        const bool result = stopped.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
        etw.endSession();
        stopped.wait();
        return result;
    }

private slots:
    void eventsAreReported()
    {
        FakeEtw etw;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        TestProcess process{QCoreApplication::applicationFilePath().toStdWString()};
        QVERIFY(etw.deliver({process}));
        QCOMPARE(counts._started.load(), 1);
        QCOMPARE(counts._lastPid.load(), process.pid());
        QVERIFY(etw.deliver({process, false}));
        QCOMPARE(counts._exited.load(), 1);
        QVERIFY(stops(trace, etw));
        QCOMPARE(counts._lost.load(), 0);
    }

    // Otherwise, events can be lost when another session on the computer is full
    void sessionIsIndependent()
    {
        FakeEtw etw;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        QVERIFY(etw._logFileMode & EVENT_TRACE_INDEPENDENT_SESSION_MODE);
    }

    void endedSessionIsRestarted()
    {
        FakeEtw etw;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        etw.endSession();
        // Events were missed while there was no session
        QTRY_VERIFY(counts._lost > 0);
        TestProcess process{QCoreApplication::applicationFilePath().toStdWString()};
        QVERIFY(etw.deliver({process}));
        QCOMPARE(counts._started.load(), 1);
        QVERIFY(stops(trace, etw));
    }

    void stopReturnsIfSessionCannotBeStopped()
    {
        FakeEtw etw;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        etw._failStop = true;
        QVERIFY(stops(trace, etw));
    }

    // Events that are waiting when the trace is stopped are no longer needed
    void stopSkipsWaitingEvents()
    {
        FakeEtw etw;
        Counts counts;
        counts._onStarted = []{::Sleep(20);};
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        TestProcess process{QCoreApplication::applicationFilePath().toStdWString()};
        etw.send(std::vector<ProcessEvent>(200, {process}));
        QTRY_VERIFY(counts._started > 0);
        const int before{counts._started};
        QVERIFY(stops(trace, etw));
        QVERIFY2(counts._started - before <= 2, qPrintable(QString::number(counts._started - before)));
    }

    // An error while handling an event (such as running out of memory) can't
    // end the daemon.  It has to be treated like a lost event.
    void errorInCallbackIsHandled()
    {
        FakeEtw etw;
        Counts counts;
        std::atomic<bool> fail{true};
        counts._onStarted = [&]
        {
            if(fail.exchange(false))
                throw std::bad_alloc{};
        };
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        TestProcess process{QCoreApplication::applicationFilePath().toStdWString()};
        QVERIFY(etw.deliver({process}));
        QTRY_VERIFY(counts._lost > 0);
        QVERIFY(etw.deliver({process}));
        QCOMPARE(counts._started.load(), 2);
    }

    void startFailsWithoutThreads_data()
    {
        QTest::addColumn<int>("thread");
        QTest::newRow("first") << 1;
        QTest::newRow("second") << 2;
    }
    void startFailsWithoutThreads()
    {
        QFETCH(int, thread);
        FakeEtw etw;
        Counts counts;
        ImportHook hook{"_beginthreadex", reinterpret_cast<void*>(&beginThread)};
        WinProcessTrace trace{counts.callbacks()};
        failThread = thread;
        bool started{true}, threw{false};
        try
        {
            started = trace.start();
        }
        catch(const std::exception &)
        {
            threw = true;
        }
        failThread = 0;
        QVERIFY(!threw);
        QVERIFY(!started);
        QVERIFY(!etw.active());
    }

    // EVENT_TRACE_CONTROL_QUERY is the documented way to get this
    void lostEventsAreQueried()
    {
        FakeEtw etw;
        etw._flushReturnsLost = false;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        ++etw._lost;
        QTRY_VERIFY(counts._lost > 0);
    }

    // Checking all processes takes some time, if that's done every time events
    // are lost it can cause more events to be lost.
    void lostEventReportsAreLimited()
    {
        FakeEtw etw;
        Counts counts;
        WinProcessTrace trace{counts.callbacks()};
        QVERIFY(trace.start());
        etw._keepLosing = true;
        QTRY_VERIFY(counts._lost > 0);  // Right away for the first one
        QTest::qWait(3000);
        QCOMPARE(counts._lost.load(), 1);
        // Losses since then still have to be reported
        etw._keepLosing = false;
        QTRY_COMPARE(counts._lost.load(), 2);
    }
};

QTEST_GUILESS_MAIN(tst_win_processtrace)
#include TEST_MOC
