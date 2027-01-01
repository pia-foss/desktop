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

#include "win_processtrace.h"
#include <kapps_core/src/logger.h>
#include <kapps_core/src/stringslice.h>
#include <kapps_core/src/win/win_error.h>
#include <tdh.h>
#include <climits>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <vector>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "tdh.lib")

namespace kapps { namespace net {

namespace
{
    // Microsoft-Windows-Kernel-Process.  Its events can be shown with:
    //   (Get-WinEvent -ListProvider Microsoft-Windows-Kernel-Process).Events
    const GUID kernelProcessProvider{0x22fb2cd6, 0x0e7b, 0x422b,
        {0xa0, 0xc7, 0x2f, 0xad, 0x1f, 0xd0, 0xe7, 0x16}};
    constexpr ULONGLONG processKeyword{0x10};
    constexpr USHORT processStartId{1}, processStopId{2};

    // ETW only delivers a buffer when it's full or flushed.  The session's own
    // flush timer can't go below 1 second, so we flush it ourselves to identify
    // new helper processes quickly.
    constexpr DWORD flushIntervalMs{100};
    constexpr DWORD restartDelayMs{1000};
    // Give up if the session has to be restarted this many times without
    // running for at least stableSessionMs.
    constexpr unsigned maxRestarts{3};
    constexpr ULONGLONG stableSessionMs{60000};
    // Give up if this many events in a row can't be read, some versions of
    // Windows could have a different event format.
    constexpr unsigned maxUnreadable{3};
    // The receiver checks all running processes when events are missed, so don't
    // ask for that too often.
    constexpr ULONGLONG missedIntervalMs{5000};
    // Wait until the provider is enabled, so no events are missed after start()
    constexpr ULONG enableTimeoutMs{2000};

    // EVENT_TRACE_PROPERTIES is followed by space for the session name
    struct SessionProperties
    {
        EVENT_TRACE_PROPERTIES _props;
        wchar_t _name[1024];
    };

    void initProperties(SessionProperties &properties)
    {
        properties = {};
        properties._props.Wnode.BufferSize = sizeof(properties);
        properties._props.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        properties._props.LoggerNameOffset = offsetof(SessionProperties, _name);
    }

    // Each process using this library needs its own session, but it should have
    // the same name each time, so a session left behind by a crash is replaced.
    std::wstring getSessionName()
    {
        wchar_t path[2048]{};
        ::GetModuleFileNameW(nullptr, path, 2047);
        const wchar_t *pName = std::wcsrchr(path, L'\\');
        return std::wstring{L"KApps process monitor - "} + (pName ? pName + 1 : path);
    }

    // Read a property by name; the layout depends on the version of Windows.
    bool readProperty(EVENT_RECORD &event, const wchar_t *pName,
                      std::vector<BYTE> &value)
    {
        PROPERTY_DATA_DESCRIPTOR property{};
        property.PropertyName = reinterpret_cast<ULONGLONG>(pName);
        property.ArrayIndex = ULONG_MAX;
        ULONG size{0};
        ULONG err = ::TdhGetPropertySize(&event, 0, nullptr, 1, &property, &size);
        if(err == ERROR_SUCCESS)
        {
            value.resize(size);
            err = ::TdhGetProperty(&event, 0, nullptr, 1, &property, size, value.data());
        }
        if(err != ERROR_SUCCESS)
        {
            KAPPS_CORE_WARNING() << "Can't read" << core::WStringSlice{pName}
                << "from process event -" << core::WinErrTracer{err};
            return false;
        }
        return true;
    }

    template<class T>
    bool readProperty(EVENT_RECORD &event, const wchar_t *pName, T &value)
    {
        std::vector<BYTE> data;
        if(!readProperty(event, pName, data) || data.size() != sizeof(value))
            return false;
        std::memcpy(&value, data.data(), sizeof(value));
        return true;
    }

    bool readProperty(EVENT_RECORD &event, const wchar_t *pName, std::wstring &value)
    {
        std::vector<BYTE> data;
        if(!readProperty(event, pName, data))
            return false;
        value.resize(data.size() / sizeof(wchar_t));
        std::memcpy(&value[0], data.data(), value.size() * sizeof(wchar_t));
        // The data include a terminating null character
        value.resize(std::wcslen(value.c_str()));
        return true;
    }

    bool readProcessStart(EVENT_RECORD &event, WinProcessTrace::ProcessStart &start)
    {
        return readProperty(event, L"ProcessID", start._pid) &&
            readProperty(event, L"ParentProcessID", start._parentPid) &&
            readProperty(event, L"CreateTime", start._createTime) &&
            readProperty(event, L"ImageName", start._ntImagePath);
    }

    bool readProcessExit(EVENT_RECORD &event, DWORD &pid, FILETIME &createTime)
    {
        return readProperty(event, L"ProcessID", pid) &&
            readProperty(event, L"CreateTime", createTime);
    }
}

WinProcessTrace::WinProcessTrace(Callbacks callbacks)
    : _callbacks{std::move(callbacks)}, _sessionName{getSessionName()},
      _stopEvent{::CreateEventW(nullptr, TRUE, FALSE, nullptr)}, _session{0},
      _trace{INVALID_PROCESSTRACE_HANDLE}, _stopping{false}, _missedEvents{false},
      _failed{false}, _unreadableEvents{0}
{
}

WinProcessTrace::~WinProcessTrace()
{
    stop();
}

bool WinProcessTrace::start()
{
    try
    {
        if(!_stopEvent || !openSession())
            return false;
        // Create traceThread() last.  If that fails, no event callbacks have
        // been called, so stop() can't wait for one (the caller could hold a
        // lock that they need).
        _flushThread = std::thread{[this]{flushThread();}};
        _traceThread = std::thread{[this]{traceThread();}};
        return true;
    }
    catch(const std::exception &ex)
    {
        KAPPS_CORE_WARNING() << "Can't start process trace -" << ex.what();
    }
    stop();
    return false;
}

void WinProcessTrace::stop()
{
    {
        std::lock_guard<std::mutex> lock{_sessionMutex};
        _stopping = true;
        if(_stopEvent)
            ::SetEvent(_stopEvent.get());
        if(_session)
        {
            ULONG err = controlSession(EVENT_TRACE_CONTROL_STOP);
            if(err != ERROR_SUCCESS && err != ERROR_WMI_INSTANCE_NOT_FOUND)
            {
                // It'll be replaced if the trace is started again
                KAPPS_CORE_WARNING() << "Can't stop process trace session -"
                    << core::WinErrTracer{err};
            }
        }
        _session = 0;
        // Either of these causes ProcessTrace() to return, this still works if
        // the session couldn't be stopped.
        closeTrace();
    }
    if(_traceThread.joinable())
        _traceThread.join();
    if(_flushThread.joinable())
        _flushThread.join();
}

void WinProcessTrace::closeTrace()
{
    if(_trace != INVALID_PROCESSTRACE_HANDLE)
        ::CloseTrace(_trace);
    _trace = INVALID_PROCESSTRACE_HANDLE;
}

ULONG WinProcessTrace::controlSession(ULONG code, ULONG *pEventsLost)
{
    SessionProperties properties;
    initProperties(properties);
    ULONG err = ::ControlTraceW(0, _sessionName.c_str(), &properties._props, code);
    if(err == ERROR_SUCCESS && pEventsLost)
    {
        *pEventsLost = properties._props.EventsLost +
            properties._props.RealTimeBuffersLost;
    }
    return err;
}

ULONG WinProcessTrace::startSession()
{
    SessionProperties properties;
    initProperties(properties);
    properties._props.Wnode.ClientContext = 1;  // QPC timestamps
    // There are few events, and they have to be in order, so don't use a
    // buffer per processor.  The session is independent, otherwise events
    // could be lost when another session using this provider is full.
    properties._props.LogFileMode = EVENT_TRACE_REAL_TIME_MODE |
        EVENT_TRACE_NO_PER_PROCESSOR_BUFFERING |
        EVENT_TRACE_INDEPENDENT_SESSION_MODE;
    properties._props.BufferSize = 64;  // KB
    properties._props.MinimumBuffers = 4;
    properties._props.MaximumBuffers = 32;
    properties._props.FlushTimer = 1;
    return ::StartTraceW(&_session, _sessionName.c_str(), &properties._props);
}

ULONG WinProcessTrace::openTrace()
{
    ULONG err = ::EnableTraceEx2(_session, &kernelProcessProvider,
                                 EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                                 TRACE_LEVEL_INFORMATION, processKeyword, 0,
                                 enableTimeoutMs, nullptr);
    if(err != ERROR_SUCCESS)
        return err;

    EVENT_TRACE_LOGFILEW logFile{};
    logFile.LoggerName = const_cast<wchar_t*>(_sessionName.c_str());
    logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME |
        PROCESS_TRACE_MODE_EVENT_RECORD;
    logFile.EventRecordCallback = &WinProcessTrace::eventCallback;
    logFile.BufferCallback = &WinProcessTrace::bufferCallback;
    logFile.Context = this;
    _trace = ::OpenTraceW(&logFile);
    return _trace == INVALID_PROCESSTRACE_HANDLE ? ::GetLastError() : ERROR_SUCCESS;
}

bool WinProcessTrace::openSession()
{
    std::lock_guard<std::mutex> lock{_sessionMutex};
    if(_stopping)
        return false;

    ULONG err = startSession();
    if(err == ERROR_ALREADY_EXISTS)
    {
        KAPPS_CORE_INFO() << "Replacing existing process trace session";
        controlSession(EVENT_TRACE_CONTROL_STOP);
        err = startSession();
    }
    if(err != ERROR_SUCCESS)
    {
        KAPPS_CORE_WARNING() << "Can't start process trace session -"
            << core::WinErrTracer{err};
        _session = 0;
        return false;
    }

    err = openTrace();
    if(err != ERROR_SUCCESS)
    {
        KAPPS_CORE_WARNING() << "Can't receive process events -"
            << core::WinErrTracer{err};
        controlSession(EVENT_TRACE_CONTROL_STOP);
        _session = 0;
        return false;
    }

    KAPPS_CORE_INFO() << "Started process trace session";
    return true;
}

void WinProcessTrace::traceThread()
{
    try
    {
        processEvents();
    }
    catch(...)  // Such as running out of memory
    {
        _failed = true;
    }
}

bool WinProcessTrace::restartSession(unsigned &restarts)
{
    do
    {
        if(restarts >= maxRestarts)
        {
            KAPPS_CORE_WARNING() << "Can't keep process trace session running";
            _failed = true;
            return false;
        }
        // Restart right away the first time
        if(::WaitForSingleObject(_stopEvent.get(), restarts ? restartDelayMs : 0) != WAIT_TIMEOUT)
            return false;
        ++restarts;
    }
    while(!openSession());

    _missedEvents = true;
    return true;
}

void WinProcessTrace::processEvents()
{
    unsigned restarts{0};
    for(;;)
    {
        TRACEHANDLE trace;
        {
            std::lock_guard<std::mutex> lock{_sessionMutex};
            trace = _trace;
        }
        const ULONGLONG startTime{::GetTickCount64()};
        // Returns when the session is stopped or the trace is closed.  (If
        // stop() just closed it, this fails.)
        ULONG err = ::ProcessTrace(&trace, 1, nullptr, nullptr);
        {
            std::lock_guard<std::mutex> lock{_sessionMutex};
            if(_stopping)
                return;
            closeTrace();
        }

        // That wasn't due to stop(), so something else stopped the session (an
        // administrator can do that).  Try to restart it.
        KAPPS_CORE_WARNING() << "Process trace session ended unexpectedly, restart it -"
            << core::WinErrTracer{err};
        if(::GetTickCount64() - startTime >= stableSessionMs)
            restarts = 0;
        if(!restartSession(restarts))
            return;
    }
}

void WinProcessTrace::flushThread()
{
    ULONG lastLost{0};
    ULONGLONG nextMissedTime{0};
    while(::WaitForSingleObject(_stopEvent.get(), flushIntervalMs) == WAIT_TIMEOUT)
    {
        // These fail if the session was stopped; traceThread() handles that.
        ULONG lost{0};
        controlSession(EVENT_TRACE_CONTROL_FLUSH);
        if(controlSession(EVENT_TRACE_CONTROL_QUERY, &lost) == ERROR_SUCCESS)
        {
            // (The count starts again if the session was restarted.)
            if(lost > lastLost)
                _missedEvents = true;
            lastLost = lost;
        }

        try
        {
            if(_failed)
            {
                _callbacks._failed();
                return;
            }
            const ULONGLONG now{::GetTickCount64()};
            if(now >= nextMissedTime && _missedEvents.exchange(false))
            {
                nextMissedTime = now + missedIntervalMs;
                KAPPS_CORE_WARNING() << "Missed process events -" << lost
                    << "lost by this session";
                _callbacks._eventsLost();
            }
        }
        catch(...)
        {
            // Such as running out of memory.  Try again later (this has no
            // effect if _failed is set, that's always tried again).
            _missedEvents = true;
        }
    }
}

ULONG WINAPI WinProcessTrace::bufferCallback(EVENT_TRACE_LOGFILEW *pLogFile)
{
    // ProcessTrace() returns if this is FALSE
    return !static_cast<WinProcessTrace*>(pLogFile->Context)->_stopping;
}

void WINAPI WinProcessTrace::eventCallback(EVENT_RECORD *pEvent)
{
    WinProcessTrace &trace = *static_cast<WinProcessTrace*>(pEvent->UserContext);
    // Skip any events that are still waiting when we're done
    if(trace._stopping || trace._failed)
        return;
    try
    {
        trace.handleEvent(*pEvent);
    }
    catch(...)
    {
        // Such as running out of memory.  Exceptions can't be thrown through
        // ProcessTrace(), and tracing this could throw again.
        trace._missedEvents = true;
    }
}

void WinProcessTrace::handleEvent(EVENT_RECORD &event)
{
    // ETW also sends some events of its own
    if(!::IsEqualGUID(event.EventHeader.ProviderId, kernelProcessProvider))
        return;

    if(event.EventHeader.EventDescriptor.Id == processStartId)
    {
        ProcessStart start{};
        if(readProcessStart(event, start))
        {
            _unreadableEvents = 0;
            _callbacks._processStarted(start);
        }
        else
            unreadableEvent();
    }
    else if(event.EventHeader.EventDescriptor.Id == processStopId)
    {
        DWORD pid{};
        FILETIME createTime{};
        if(readProcessExit(event, pid, createTime))
        {
            // (Don't reset _unreadableEvents, exits are no use without starts)
            _callbacks._processExited(pid, createTime);
        }
        else
            unreadableEvent();
    }
}

void WinProcessTrace::unreadableEvent()
{
    _missedEvents = true;
    if(++_unreadableEvents >= maxUnreadable)
    {
        KAPPS_CORE_WARNING() << "Can't read process events";
        _failed = true;
    }
}

}}
