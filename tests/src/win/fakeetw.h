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

#ifndef TESTS_WIN_FAKEETW_H
#define TESTS_WIN_FAKEETW_H

#include "testprocess.h"
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>
#include <Psapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

namespace wintest {

// A process event.  (Create this while the process is still running.)
struct ProcessEvent
{
    ProcessEvent(const TestProcess &process, bool isStart = true)
        : _start{isStart}, _pid{process.pid()}, _parentPid{process.parentPid()},
          _createTime{process.createTime()}
    {
        wchar_t path[2048]{};
        _path.assign(path, ::GetProcessImageFileNameW(process.open().get(), path, 2048));
    }

    bool _start;
    DWORD _pid, _parentPid;
    FILETIME _createTime;
    std::wstring _path;
};

// Replaces the ETW functions used by WinProcessTrace, so a test can control
// exactly which events are received and which functions fail.  A real session
// needs administrator rights, and its failures can't be caused reliably.
class FakeEtw
{
public:
    FakeEtw()
    {
        instance() = this;
        _hooks.emplace_back(new ImportHook{"StartTraceW", reinterpret_cast<void*>(&startTrace)});
        _hooks.emplace_back(new ImportHook{"ControlTraceW", reinterpret_cast<void*>(&controlTrace)});
        _hooks.emplace_back(new ImportHook{"EnableTraceEx2", reinterpret_cast<void*>(&enableTrace)});
        _hooks.emplace_back(new ImportHook{"OpenTraceW", reinterpret_cast<void*>(&openTrace)});
        _hooks.emplace_back(new ImportHook{"ProcessTrace", reinterpret_cast<void*>(&processTrace)});
        _hooks.emplace_back(new ImportHook{"CloseTrace", reinterpret_cast<void*>(&closeTrace)});
        _hooks.emplace_back(new ImportHook{"TdhGetPropertySize", reinterpret_cast<void*>(&propertySize)});
        _hooks.emplace_back(new ImportHook{"TdhGetProperty", reinterpret_cast<void*>(&property)});
    }

    // End the session, like an administrator can with logman.exe
    void endSession()
    {
        std::lock_guard<std::mutex> lock{_mutex};
        _active = false;
        _changed.notify_all();
    }
    bool active() const
    {
        std::lock_guard<std::mutex> lock{_mutex};
        return _active;
    }
    // All of these are delivered in one buffer
    void send(const std::vector<ProcessEvent> &events)
    {
        std::lock_guard<std::mutex> lock{_mutex};
        _events.insert(_events.end(), events.begin(), events.end());
        _changed.notify_all();
    }
    // Send an event and wait until it has been handled
    bool deliver(const ProcessEvent &event)
    {
        const int before{_handled};
        send({event});
        return QTest::qWaitFor([&]{return _handled > before;}, 10000);
    }

    // Functions that fail
    std::atomic<bool> _failStart{false}, _failStop{false}, _failDecode{false};
    // Total number of lost events, and whether more are lost all the time
    std::atomic<ULONG> _lost{0};
    std::atomic<bool> _keepLosing{false};
    // EVENT_TRACE_CONTROL_FLUSH isn't documented to return the lost events
    std::atomic<bool> _flushReturnsLost{true};
    // What has been done
    std::atomic<int> _starts{0}, _handled{0};
    std::atomic<ULONG> _logFileMode{0};

private:
    static FakeEtw *&instance() {static FakeEtw *pInstance{}; return pInstance;}

    static ULONG WINAPI startTrace(TRACEHANDLE *pSession, LPCWSTR, EVENT_TRACE_PROPERTIES *pProps)
    {
        FakeEtw &etw = *instance();
        ++etw._starts;
        if(etw._failStart)
            return ERROR_NO_SYSTEM_RESOURCES;
        std::lock_guard<std::mutex> lock{etw._mutex};
        etw._logFileMode = pProps->LogFileMode;
        etw._active = true;
        etw._lost = 0;
        *pSession = 1;
        return ERROR_SUCCESS;
    }
    static ULONG WINAPI controlTrace(TRACEHANDLE, LPCWSTR, EVENT_TRACE_PROPERTIES *pProps, ULONG code)
    {
        FakeEtw &etw = *instance();
        if(code == EVENT_TRACE_CONTROL_STOP && etw._failStop)
            return ERROR_NO_SYSTEM_RESOURCES;
        if(!etw.active())
            return ERROR_WMI_INSTANCE_NOT_FOUND;
        if(code == EVENT_TRACE_CONTROL_STOP)
            etw.endSession();
        else if(code == EVENT_TRACE_CONTROL_FLUSH && etw._keepLosing)
            ++etw._lost;
        if(code == EVENT_TRACE_CONTROL_QUERY || etw._flushReturnsLost)
            pProps->EventsLost = etw._lost;
        return ERROR_SUCCESS;
    }
    static ULONG WINAPI enableTrace(TRACEHANDLE, LPCGUID pProvider, ULONG, UCHAR,
                                    ULONGLONG, ULONGLONG, ULONG, ENABLE_TRACE_PARAMETERS *)
    {
        instance()->_provider = *pProvider;
        return ERROR_SUCCESS;
    }
    static TRACEHANDLE WINAPI openTrace(EVENT_TRACE_LOGFILEW *pLogFile)
    {
        FakeEtw &etw = *instance();
        std::lock_guard<std::mutex> lock{etw._mutex};
        etw._logFile = *pLogFile;
        etw._open = true;
        return 1;
    }
    static ULONG WINAPI closeTrace(TRACEHANDLE)
    {
        FakeEtw &etw = *instance();
        std::lock_guard<std::mutex> lock{etw._mutex};
        etw._open = false;
        etw._changed.notify_all();
        return ERROR_SUCCESS;
    }
    // Returns when the session has ended and its events have been delivered, or
    // after the current buffer if the trace is closed or the buffer callback
    // returns FALSE.
    static ULONG WINAPI processTrace(TRACEHANDLE *, ULONG, LPFILETIME, LPFILETIME)
    {
        FakeEtw &etw = *instance();
        for(;;)
        {
            std::deque<ProcessEvent> buffer;
            EVENT_TRACE_LOGFILEW logFile;
            {
                std::unique_lock<std::mutex> lock{etw._mutex};
                etw._changed.wait(lock, [&]{return !etw._active || !etw._open || !etw._events.empty();});
                if(!etw._open || etw._events.empty())
                    return ERROR_SUCCESS;
                buffer.swap(etw._events);
                logFile = etw._logFile;
            }
            for(auto &event : buffer)
            {
                EVENT_RECORD record{};
                record.EventHeader.ProviderId = etw._provider;
                record.EventHeader.EventDescriptor.Id = event._start ? 1 : 2;
                record.UserData = &event;
                record.UserContext = logFile.Context;
                logFile.EventRecordCallback(&record);
                ++etw._handled;
            }
            if(logFile.BufferCallback && !logFile.BufferCallback(&logFile))
                return ERROR_CANCELLED;
        }
    }

    static ULONG getProperty(EVENT_RECORD *pRecord, const PROPERTY_DATA_DESCRIPTOR &descriptor,
                             const void *&pData, ULONG &size)
    {
        const ProcessEvent &event = *static_cast<ProcessEvent*>(pRecord->UserData);
        const std::wstring name{reinterpret_cast<const wchar_t*>(descriptor.PropertyName)};
        if(instance()->_failDecode)
            return ERROR_NOT_FOUND;
        if(name == L"ProcessID")
            {pData = &event._pid; size = sizeof(event._pid);}
        else if(name == L"ParentProcessID")
            {pData = &event._parentPid; size = sizeof(event._parentPid);}
        else if(name == L"CreateTime")
            {pData = &event._createTime; size = sizeof(event._createTime);}
        else if(name == L"ImageName")
            {pData = event._path.c_str(); size = static_cast<ULONG>((event._path.size() + 1) * sizeof(wchar_t));}
        else
            return ERROR_NOT_FOUND;
        return ERROR_SUCCESS;
    }
    static ULONG WINAPI propertySize(EVENT_RECORD *pRecord, ULONG, TDH_CONTEXT *, ULONG,
                                     PROPERTY_DATA_DESCRIPTOR *pDescriptor, ULONG *pSize)
    {
        const void *pData{};
        return getProperty(pRecord, *pDescriptor, pData, *pSize);
    }
    static ULONG WINAPI property(EVENT_RECORD *pRecord, ULONG, TDH_CONTEXT *, ULONG,
                                 PROPERTY_DATA_DESCRIPTOR *pDescriptor, ULONG size, BYTE *pBuffer)
    {
        const void *pData{};
        ULONG actual{};
        ULONG err = getProperty(pRecord, *pDescriptor, pData, actual);
        if(err == ERROR_SUCCESS)
            std::memcpy(pBuffer, pData, std::min(size, actual));
        return err;
    }

    mutable std::mutex _mutex;
    std::condition_variable _changed;
    bool _active{false}, _open{false};
    std::deque<ProcessEvent> _events;
    EVENT_TRACE_LOGFILEW _logFile{};
    GUID _provider{};
    std::vector<std::unique_ptr<ImportHook>> _hooks;
};

}

#endif
