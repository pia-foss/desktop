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

#pragma once
#include <kapps_core/core.h>
#include <kapps_core/src/win/win_handle.h>
#include <evntrace.h>
#include <evntcons.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace kapps { namespace net {

// WinProcessTrace reports process starts and exits using an Event Tracing for
// Windows (ETW) session with the Microsoft-Windows-Kernel-Process provider.
//
// The kernel writes these events as they happen, so nothing is polled, and even
// processes that exit right away are reported.  All events go through one
// buffer, so they're in order - in particular, a process's exit is always
// reported after the start of any process it created.
//
// This requires administrator rights.
class WinProcessTrace
{
public:
    struct ProcessStart
    {
        DWORD _pid, _parentPid;
        FILETIME _createTime;
        // Path to the executable - an NT path (\Device\HarddiskVolume1\...)
        std::wstring _ntImagePath;
    };

    // These are called from threads owned by WinProcessTrace.  None of them are
    // called after stop() returns.
    struct Callbacks
    {
        std::function<void(const ProcessStart &)> _processStarted;
        std::function<void(DWORD, const FILETIME &)> _processExited;
        // Some events were missed, so running processes have to be checked
        // again.  This is called at most once every few seconds.
        std::function<void()> _eventsLost;
        // The trace doesn't work any more, and nothing else will be reported.
        // (This can't call stop(), since that waits for this callback.)
        std::function<void()> _failed;
    };

public:
    WinProcessTrace(Callbacks callbacks);
    ~WinProcessTrace();

private:
    // Not copiable - threads and ETW refer to this object
    WinProcessTrace(const WinProcessTrace &) = delete;
    WinProcessTrace &operator=(const WinProcessTrace &) = delete;

public:
    // Start tracing.  If this returns true, any process created from now on
    // will be reported.  If something else stops the session later, it's
    // restarted, or _failed is called if that's not possible.
    bool start();
    // Stop tracing.  Events that haven't been handled yet are discarded.  Don't
    // hold any lock that the callbacks could take.
    void stop();

private:
    static void WINAPI eventCallback(EVENT_RECORD *pEvent);
    static ULONG WINAPI bufferCallback(EVENT_TRACE_LOGFILEW *pLogFile);
    void handleEvent(EVENT_RECORD &event);
    void unreadableEvent();
    // Create the session and open it.  Fails if stop() was called.
    bool openSession();
    // Parts of openSession(), these return a Win32 error code.
    ULONG startSession();
    ULONG openTrace();
    // Open the session again after something else stopped it.  Returns false if
    // stop() was called, or if that has failed too many times.
    bool restartSession(unsigned &restarts);
    // Send a control code to the session.  If pEventsLost is given, it receives
    // the total number of events (or buffers) lost.
    ULONG controlSession(ULONG code, ULONG *pEventsLost = nullptr);
    // Close _trace.  _sessionMutex must be held.
    void closeTrace();
    void traceThread();
    void processEvents();
    void flushThread();

private:
    const Callbacks _callbacks;
    const std::wstring _sessionName;
    // Signaled by stop()
    WinHandle _stopEvent;
    // Protects _session and _trace, and prevents starting a session after stop()
    std::mutex _sessionMutex;
    TRACEHANDLE _session;
    TRACEHANDLE _trace;
    std::atomic<bool> _stopping;
    // Set by either thread, flushThread() calls the callbacks for these.
    std::atomic<bool> _missedEvents, _failed;
    // Number of events in a row that couldn't be read - used by traceThread()
    unsigned _unreadableEvents;
    std::thread _traceThread, _flushThread;
};

}}
