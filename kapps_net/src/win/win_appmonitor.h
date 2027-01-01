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
#include "win_calloutcontrol.h"
#include "win_firewall.h"
#include "win_processtrace.h"
#include <kapps_core/src/win/win_com.h>
#include <kapps_core/src/win/win_handle.h>
#include <kapps_core/src/win/win_wait.h>
#include <kapps_core/src/workqueue.h>
#include <kapps_core/src/coresignal.h>
#include <WbemIdl.h>
#include <atomic>
#include <memory>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <functional>
#include <mutex>

namespace kapps { namespace net {

// WinAppTracker is part of the implementation of WinAppMonitor.  It keeps track
// of the current set of excluded apps, and it is notified when processes are
// created/destroyed.
//
// This mainly manages container logistics for WinAppMonitor.  We need to be
// able to find processes by either exclued app ID or PID, like a bimap.  This
// is constructed here using a set and a map.
//
// We don't keep track of a full "process tree" - we just keep track of the
// descendants of a specified app ID as a group.  The consequence of this is
// that adding/removing a new app that has been launched as a child of another
// app won't necessarily be able to move around existing descendants of the new
// app.  We have a blanket warning that "apps may need to be restarted" when
// changing app settings though, so this is acceptable.
class KAPPS_NET_EXPORT WinAppTracker
{
public:
    using Pid_t = DWORD;

    enum class SplitType
    {
        Excluded,
        VpnOnly
    };

private:
    // This container is used to hold the current "exclude" app IDs, along with
    // all PIDs currently associated with those app IDs, and the signing subject
    // names found in the excluded app.
    //
    // This is an ordered map so iterators to unmodified elements remain valid
    // through erase/emplace (we keep iterators in _procData).
    struct ExcludedAppData
    {
        // Executable path for this app; link target for a link or the same as
        // the rule path if it's a manually browsed executable.
        std::wstring _targetPath;
        std::set<std::wstring> _signerNames;
        std::unordered_set<Pid_t> _runningProcesses;
    };
    using ExcludedApps_t = std::map<std::shared_ptr<const AppIdKey>,
                                    ExcludedAppData,
                                    core::PtrValueLess>;
    struct ProcessData
    {
        // Handle to the process - ensures that the PID isn't reused until we
        // clean up our data following process exit.  Null if the process had
        // already exited when we received its start event.
        WinHandle _procHandle;
        // Waiter to signal us when the process exits.  (This has to be
        // destroyed before _procHandle is closed.)
        std::unique_ptr<core::WinSingleWait> _pWaiter;
        // The process's app ID, if one could be found
        std::shared_ptr<const AppIdKey> _pProcAppId;
        // When we started tracking this process (FILETIME value)
        std::uint64_t _addedTime;
        // The process's location in _excludedApps - used to remove this
        // process and to find the excluded app ID associated with this process.
        ExcludedApps_t::iterator _excludedAppPos;
    };
    // A process that was being tracked when its app rule was removed.
    struct RemovedProcess
    {
        // _excludedAppPos isn't valid in this data
        ProcessData _data;
        // The app ID of the rule that was removed
        std::shared_ptr<const AppIdKey> _pRuleAppId;
    };

    // This map contains data about the excluded processes, and also provides a
    // way to look up processes by PID alone.
    using ProcDataMap = std::unordered_map<Pid_t, ProcessData>;

public:
    // waitCleanupThread is used to clean up WinSingleWait objects that trigger,
    // since we can't destroy them during the callback function.
    // WinSplitTunnelTracker provides this thread; the WinAppTrackers all share
    // it.
    WinAppTracker(SplitType type, core::WorkThread &cleanupThread);
    ~WinAppTracker();
    WinAppTracker(const WinAppTracker &) = delete;
    WinAppTracker &operator=(const WinAppTracker &) = delete;

public:
    // Get all the current known app IDs for this rule type.
    AppIdSet getAppIds() const;

    // Get the processes that are being tracked, with the rule for each one.
    std::vector<CalloutControl::Process> getProcesses() const;

    // Set the current split tunnel rules.  Returns true if we need to monitor
    // for process creation (returns false if there is no way processCreated()
    // would ever match a process, which allows WinAppMonitor to shut down the
    // monitor when not needed).
    bool setSplitTunnelRules(const std::unordered_set<std::wstring> &executables);

    // Set whether processExited() will be called for each process that exits.
    // Otherwise, the tracker waits on each process handle.
    void setExitEvents(bool exitEvents);

    // A process has exited (ignored if it isn't tracked).  createTime is its
    // creation time as a FILETIME value, since the PID could have been reused.
    void processExited(Pid_t pid, std::uint64_t createTime);

    // Remove processes that exited before a time (a FILETIME value, or
    // UINT64_MAX to also remove any that can't be checked), since their exit
    // events could have been missed.  Returns true if there are processes that
    // have exited, but possibly not before that time.
    bool removeExited(std::uint64_t beforeTime);

    // A process with this PID was found.  If we're still tracking another one
    // that had already exited, its exit event was missed.
    void pidReused(Pid_t pid);

    // Check if a newly created process matches one of our app rules (directly,
    // not as a descendant).  If it does, this takes the process handle and app
    // ID - there's no need to check any other trackers in that case.  (The app
    // ID indicates this to the caller, the handle may have been null already.)
    void checkMatchingProcess(WinHandle &procHandle,
                              std::shared_ptr<AppIdKey> &pAppId, Pid_t pid);

    // Check if a newly created process is a descendant of one of the other
    // processes we are tracking.  Like checkMatchingProcess(), this takes the
    // process handle and app ID if it matches.
    void checkMatchingChild(WinHandle &procHandle,
                            std::shared_ptr<AppIdKey> &pAppId,
                            const std::wstring &imgPath, Pid_t pid, Pid_t parentPid);

    // Check if a newly created process's parent matches one of our rules, and
    // if so, check if the child should now be tracked as a descendant.
    // - If the parent matches, this takes the parent handle and app ID.
    // - If the child also matches, this takes the child process handle and app
    //   ID
    // In either case, there's no need to continue checking other trackers if
    // any handle was taken, since the parent matched this tracker.
    void checkNewParent(WinHandle &procHandle, std::shared_ptr<AppIdKey> &pAppId,
                        const std::wstring &imgPath, Pid_t pid,
                        WinHandle &parentHandle,
                        std::shared_ptr<AppIdKey> &pParentAppId,
                        Pid_t parentPid);

    // Dump the excluded app data to debug logs
    void dump() const;

private:
    void dumpNoLock() const;
    // Destroy process data on the cleanup thread.  Destroying a WinSingleWait
    // waits for its callback, and the callback locks _mutex.
    void cleanupProcess(ProcessData &data);
    void addSplitProcess(ExcludedApps_t::iterator itMatchingApp,
                         WinHandle procHandle, Pid_t pid,
                         std::shared_ptr<AppIdKey> pAppId);

    // Implementation of checkMatchingChild() - also used by checkNewParent().
    // The caller's lock on _mutex must be provided; it is unlocked if we need
    // to signal appIdsChanged.
    void checkMatchingChildImpl(std::unique_lock<std::mutex> lock,
                                WinHandle &procHandle,
                                std::shared_ptr<AppIdKey> &pAppId,
                                const std::wstring &imgPath, Pid_t pid, Pid_t parentPid);

    // Check if a new process is a descendant of an excluded app - provide the
    // parent process ID and the child process's image file path.
    //
    // Returns the position in _apps if it is, or the end() iterator if it
    // isn't.
    ExcludedApps_t::iterator isAppDescendant(Pid_t parentPid, const std::wstring &imgPath);
    // A process has exited - called by the waiters.
    void onProcessExited(HANDLE procHandle);
    // Remove a process from _removedProcesses, if it's there
    void removeRemembered(Pid_t pid);
    // Remove a process from _procData and its app
    void removeProcess(ProcDataMap::iterator itProcData);

public:
    // Signal indicating that app IDs in the tracker have changed.
    core::ThreadSignal<> appIdsChanged;
    // A process is being tracked now.  (This isn't signaled for processes that
    // are tracked again by setSplitTunnelRules().)  _mutex is locked, so don't
    // call the tracker from this signal.
    core::ThreadSignal<const CalloutControl::Process &> processAdded;

private:
    const SplitType _type;
    core::WorkThread &_cleanupThread;
    // _mutex protects _apps and _procData, because it receives method calls
    // from the WMI thread, product thread, and thread pol threads.
    mutable std::mutex _mutex;
    // These are the current app IDs for this rule type, along with all PIDs
    // currently associated with those app IDs.
    ExcludedApps_t _apps;
    ProcDataMap _procData;
    // Processes that are still running, but whose app rule was removed.  They're
    // tracked again if the rule comes back (such as when split tunnel is turned
    // off and on), since we can't match a helper if its launcher has exited.
    std::unordered_map<Pid_t, RemovedProcess> _removedProcesses;
    bool _exitEvents;
};

// WinSplitTunnelTracker managers WinAppTracker objects for each type of split
// tunnel rule.  It receives notifications from WinAppMonitor and propagates
// them to each tracker.
class KAPPS_NET_EXPORT WinSplitTunnelTracker
{
public:
    using Pid_t = WinAppTracker::Pid_t;

public:
    WinSplitTunnelTracker();

private:
    std::wstring getProcImagePath(const WinHandle &procHandle) const;
    // Get a path that can be used with Win32 APIs from an NT path
    std::wstring getNtImagePath(const std::wstring &ntPath) const;
    // Get the app ID for a process (empty if it can't be retrieved).
    std::shared_ptr<AppIdKey> getProcAppId(const WinHandle &procHandle) const;

public:
    // Get all the current known excluded app IDs - both the app IDs from rules
    // and any that have been detected as descendants.
    // The returned set is used by WinDaemon to compare against its current set
    // of app rules.  The AppIdKeys are owned by WinAppMonitor and remain valid
    // only as long as it isn't mutated.
    AppIdSet getExcludedAppIds() const;
    AppIdSet getVpnOnlyAppIds() const;

    // Get the processes that are known to belong to "VPN only" apps.
    std::vector<CalloutControl::Process> getVpnOnlyProcesses() const;

    // Set the current split tunnel rules.  Returns true if we need to monitor
    // for process creation (if any rule type returned true).
    bool setSplitTunnelRules(const std::unordered_set<std::wstring> &excludedExes,
                             const std::unordered_set<std::wstring> &vpnOnlyExes);

    // A process has been created.  The same process can be reported more than
    // once, since a scan of running processes can overlap with creation events.
    //
    // If the process has already exited, procHandle can be null if the NT path
    // to its executable is known.  parentHandle can be null if the parent can't
    // be opened.
    void processCreated(WinHandle procHandle, Pid_t pid,
                        WinHandle parentHandle, Pid_t parentPid,
                        const std::wstring &ntImagePath = {});

    // See WinAppTracker
    void setExitEvents(bool exitEvents);
    void processExited(Pid_t pid, std::uint64_t createTime);
    bool removeExited(std::uint64_t beforeTime);

    void dump() const;

public:
    // The set of app IDs has changed.
    core::ThreadSignal<> appIdsChanged;
    // See WinAppTracker::processAdded
    core::ThreadSignal<const CalloutControl::Process &> vpnOnlyProcessAdded;

private:
    // Serializes processCreated(), which checks each tracker in several steps
    std::mutex _processCreatedMutex;
    // Cleanup thread provided to each WinAppTracker so they can clean up
    // WinSingleWait objects that have triggered.
    core::WorkThread _cleanupThread;
    // It is possible (though unlikely) that we could end up identifying the
    // same executable path as both a VpnOnly app and an Excluded app (such as
    // if the shortcut and exe path both appeared as rules with different
    // types).  The VpnOnly tracker has the first chance for any given process
    // to ensure that type takes precedence.
    WinAppTracker _vpnOnly;
    WinAppTracker _excluded;
};

// WinAppMonitor monitors for child app IDs of app IDs that are excluded from
// the VPN using split tunnel.  The child app IDs identified are then also
// excluded from the VPN.
//
// This is necessary because a fair number of apps on Windows (especially
// Electron apps) invoke a "launcher" or "updater" from the Start Menu shortcut,
// which in turn invokes the actual application.  There's no reliable way to
// determine what the "actual" application is going to be ahead of time, instead
// we watch what the app does at runtime.
//
// Most of the implementation of WinAppMonitor is delegated to
// WinSplitTunnelTracker and WinAppTracker.  WinAppMonitor itself handles the
// source of process events - it starts a WinProcessTrace when any rules are
// active, and stops it if it's no longer needed.
//
// If WinProcessTrace can't be started, WinAppMonitor polls WMI instead using
// WbemEventSink.  That uses much more CPU time, and it can miss processes that
// exit quickly.
//
// Starting these and checking running processes can take a while, so this
// happens on a worker thread.
class KAPPS_NET_EXPORT WinAppMonitor
{
private:
    class WbemEventSink;

public:
    WinAppMonitor();
    ~WinAppMonitor();

private:
    // These are only used on the worker thread.

    // Start or stop monitoring to match the current rules
    void updateMonitor();
    bool connectWmi();
    bool activate();
    bool activateTrace();
    bool activateWmi();
    void deactivate();
    // Check the processes that are already running.  Returns false if that
    // failed, or if it was interrupted because _activation has changed.
    bool scanRunningProcesses(unsigned activation);
    // Events from WinProcessTrace
    void traceProcessStarted(const WinProcessTrace::ProcessStart &process);
    // If exit events were missed, remove those processes once it's safe.
    // eventTime is the time of the event being handled.
    void removeMissedExits(std::uint64_t eventTime);
    void traceEventsLost(unsigned traceId);
    void traceFailed(unsigned traceId);

public:
    // Get the current excluded app IDs; see WinAppTracker.
    AppIdSet getExcludedAppIds() const {return _tracker.getExcludedAppIds();}
    AppIdSet getVpnOnlyAppIds() const {return _tracker.getVpnOnlyAppIds();}
    // Get the "VPN only" processes that are known now, for CalloutControl.
    // vpnOnlyProcessAdded is signaled for each one that's found later.
    std::vector<CalloutControl::Process> getVpnOnlyProcesses() const
        {return _tracker.getVpnOnlyProcesses();}

    // Set the current split tunnel rules.  Processes that are already running
    // are found asynchronously; appIdsChanged is signaled if there are any.
    void setSplitTunnelRules(const std::unordered_set<std::wstring> &excludedExes,
                             const std::unordered_set<std::wstring> &vpnOnlyExes);

    // Dump the diagnostics debug logs
    void dump() const;

public:
    // The current set of excluded app IDs has changed.  (Get the current list
    // with getExcludedAppIds().)
    //
    // Note that this can be invoked from a number of different threads - the
    // WMI thread, our worker thread, thread pool threads, or even the product's
    // thread (during setSplitTunnelRules).  The connected function should
    // typically just queue a notification to the product's thread.
    core::ThreadSignal<> appIdsChanged;

    // A process belonging to a "VPN only" app was found, other than during
    // setSplitTunnelRules() - get those with getVpnOnlyProcesses().  This is
    // also invoked from different threads, and must not call WinAppMonitor.
    core::ThreadSignal<const CalloutControl::Process &> vpnOnlyProcessAdded;

private:
    WinSplitTunnelTracker _tracker;
    // Whether the current rules need the monitor
    std::atomic<bool> _monitorNeeded;
    // Incremented each time _monitorNeeded changes
    std::atomic<unsigned> _activation;
    // The current source of process events (for dump())
    std::atomic<const char *> _pSource;
    // Held while handling an event from WinProcessTrace, and while starting the
    // trace and scanning running processes, so events wait for the scan.  Don't
    // hold this when stopping the trace, that waits for events being handled.
    std::mutex _traceEventMutex;
    // Exit events before this time could have been missed, 0 if none were (see
    // removeMissedExits()).  Protected by _traceEventMutex.
    std::uint64_t _removeExitedBefore;

    // The remaining members are only used on the worker thread.

    // The last _activation when running processes were checked, or 0 if they
    // have to be checked again
    unsigned _scannedActivation;
    // Identifies the current _pTrace, so work queued by an earlier one is ignored
    unsigned _traceId;
    std::unique_ptr<WinComInit> _pComInit;
    // The process trace - created only when monitoring is active.
    std::unique_ptr<WinProcessTrace> _pTrace;
    // IWbemServices is valid once we have connected to WMI.
    WinComPtr<IWbemServices> _pSvcs;
    // The sink and stub are created only when monitoring is active and the
    // process trace couldn't be started.
    WinComPtr<WbemEventSink> _pSink;
    WinComPtr<IWbemObjectSink> _pSinkStubSink;

    // Declared last, so the thread stops before anything it uses is destroyed
    core::WorkThread _worker;
};

}}
