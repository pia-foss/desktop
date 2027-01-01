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

#ifndef TESTS_WIN_TESTPROCESS_H
#define TESTS_WIN_TESTPROCESS_H

#include <kapps_net/src/win/win_crypt.h>
#include <kapps_core/src/win/win_handle.h>
#include <QtTest>
#include <QTemporaryDir>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Helpers for tests of code that observes other processes on Windows.
namespace wintest {

// Unit tests are linked statically, so a Windows API call made by the code being
// tested can be replaced in the test executable's import table.  The original
// is restored when the ImportHook is destroyed.
class ImportHook
{
public:
    ImportHook(const char *pName, void *pReplacement)
    {
        BYTE *pBase = reinterpret_cast<BYTE*>(::GetModuleHandleW(nullptr));
        auto pDos = reinterpret_cast<IMAGE_DOS_HEADER*>(pBase);
        auto pNt = reinterpret_cast<IMAGE_NT_HEADERS*>(pBase + pDos->e_lfanew);
        const auto &imports = pNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        auto pModule = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(pBase + imports.VirtualAddress);
        for(; pModule->Name; ++pModule)
        {
            auto pNames = reinterpret_cast<IMAGE_THUNK_DATA*>(pBase + pModule->OriginalFirstThunk);
            auto pFuncs = reinterpret_cast<IMAGE_THUNK_DATA*>(pBase + pModule->FirstThunk);
            for(; pNames->u1.AddressOfData; ++pNames, ++pFuncs)
            {
                if(IMAGE_SNAP_BY_ORDINAL(pNames->u1.Ordinal))
                    continue;
                auto pImport = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(pBase + pNames->u1.AddressOfData);
                if(std::strcmp(pImport->Name, pName) != 0)
                    continue;
                void **ppFunc = reinterpret_cast<void**>(&pFuncs->u1.Function);
                _replaced.push_back({ppFunc, *ppFunc});
                write(ppFunc, pReplacement);
            }
        }
        if(_replaced.empty())
            throw std::runtime_error{std::string{"Not imported: "} + pName};
    }
    ~ImportHook()
    {
        for(const auto &replaced : _replaced)
            write(replaced.first, replaced.second);
    }
    ImportHook(const ImportHook &) = delete;
    ImportHook &operator=(const ImportHook &) = delete;

private:
    static void write(void **ppFunc, void *pValue)
    {
        DWORD oldProtect{};
        ::VirtualProtect(ppFunc, sizeof(*ppFunc), PAGE_READWRITE, &oldProtect);
        *ppFunc = pValue;
        ::VirtualProtect(ppFunc, sizeof(*ppFunc), oldProtect, &oldProtect);
    }

    std::vector<std::pair<void**, void*>> _replaced;
};

// A process that never runs any code - it's created suspended, and it's
// terminated when the TestProcess is destroyed (or if the test crashes).  If a
// parent is given, Windows records it as if the parent created this process.
class TestProcess
{
public:
    explicit TestProcess(const std::wstring &exe, const TestProcess *pParent = nullptr)
    {
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        std::vector<BYTE> attributes;
        HANDLE parentHandle = pParent ? pParent->_handle.get() : nullptr;
        DWORD flags{CREATE_SUSPENDED | CREATE_NO_WINDOW};
        if(parentHandle)
        {
            SIZE_T size{0};
            ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
            attributes.resize(size);
            startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
            ::InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
            ::UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                        PROC_THREAD_ATTRIBUTE_PARENT_PROCESS,
                                        &parentHandle, sizeof(parentHandle),
                                        nullptr, nullptr);
            flags |= EXTENDED_STARTUPINFO_PRESENT;
        }
        PROCESS_INFORMATION info{};
        std::wstring command{L'"' + exe + L'"'};
        BOOL created = ::CreateProcessW(exe.c_str(), &command[0], nullptr,
                                        nullptr, FALSE, flags, nullptr, nullptr,
                                        &startup.StartupInfo, &info);
        if(parentHandle)
            ::DeleteProcThreadAttributeList(startup.lpAttributeList);
        if(!created)
            throw std::runtime_error{"Can't create test process"};
        ::CloseHandle(info.hThread);
        _handle = WinHandle{info.hProcess};
        _pid = info.dwProcessId;
        _parentPid = pParent ? pParent->_pid : ::GetCurrentProcessId();
        ::AssignProcessToJobObject(job(), _handle.get());
    }
    ~TestProcess() {end();}
    TestProcess(const TestProcess &) = delete;
    TestProcess &operator=(const TestProcess &) = delete;

    DWORD pid() const {return _pid;}
    DWORD parentPid() const {return _parentPid;}

    // Terminate the process, but keep our handle to it
    void terminate()
    {
        ::TerminateProcess(_handle.get(), 0);
        ::WaitForSingleObject(_handle.get(), 5000);
    }
    // Terminate the process and close our handle, so nothing in this test keeps
    // the PID reserved.
    void end()
    {
        if(_handle)
            terminate();
        _handle = {};
    }

    // Get a new handle to this process, like the ones used by WinAppMonitor
    WinHandle open() const
    {
        HANDLE copy{};
        ::DuplicateHandle(::GetCurrentProcess(), _handle.get(),
                          ::GetCurrentProcess(), &copy,
                          PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, 0);
        return WinHandle{copy};
    }

    FILETIME createTime() const
    {
        FILETIME created{}, ignored1, ignored2, ignored3;
        ::GetProcessTimes(_handle.get(), &created, &ignored1, &ignored2, &ignored3);
        return created;
    }

private:
    static HANDLE job()
    {
        // Never closed explicitly, so Windows ends the processes if we crash
        static HANDLE jobHandle = []
        {
            HANDLE newJob = ::CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            ::SetInformationJobObject(newJob, JobObjectExtendedLimitInformation,
                                      &limits, sizeof(limits));
            return newJob;
        }();
        return jobHandle;
    }

    WinHandle _handle;
    DWORD _pid{}, _parentPid{};
};

// Copies of a signed Windows program with different names.  (App IDs are paths,
// so each copy is a different app, but all have the same signer.)
class SignedApps
{
public:
    // Returns false if this system has no suitable program
    bool init()
    {
        wchar_t system[MAX_PATH]{};
        ::GetSystemDirectoryW(system, MAX_PATH);
        // Most Windows programs are signed with a catalog, and only embedded
        // signatures are used to identify apps.
        for(const wchar_t *pName : {L"\\taskhostw.exe", L"\\WerFault.exe", L"\\svchost.exe"})
        {
            _source = system;
            _source += pName;
            if(!kapps::net::winGetExecutableSigners(_source).empty())
                return _dir.isValid();
        }
        return false;
    }
    std::wstring dir() const {return QDir::toNativeSeparators(_dir.path()).toStdWString();}
    std::wstring create(const wchar_t *pName) const
    {
        std::wstring path{dir() + L'\\' + pName};
        if(!::CopyFileW(_source.c_str(), path.c_str(), FALSE))
            throw std::runtime_error{"Can't copy test app"};
        return path;
    }

private:
    QTemporaryDir _dir;
    std::wstring _source;
};

}

#endif
