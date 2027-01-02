// Copyright (c) 2027 Private Internet Access, Inc.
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


#ifndef PIAWFPCONTROL_H
#define PIAWFPCONTROL_H

// Control interface between the PIA service and the callout driver.
//
// This header is shared with the service, so it uses only basic Windows types.
// Include <ntddk.h> (driver) or <windows.h> and <winioctl.h> (service) first.
//
// The service tells the driver which apps are "Only VPN" (SET_RULES).  From
// then on, the driver knows which processes may only use the VPN:
//  - a new process whose image is in the list, and
//  - a new process created by a restricted process.  The driver can't tell
//    whether it really belongs to the app, so it's "undecided", and restricted,
//    until the service decides (WAIT_UNDECIDED, then SET_PROCESS).
//
// The driver only tracks processes; what's blocked for a restricted process is
// determined by the WFP filters that reference the "protect" callouts.  The
// rules and processes stay in place if the service closes the device or stops.

#define PIA_CONTROL_DEVICE_NAME     L"\\Device\\PiaWfpCalloutControl"
#define PIA_CONTROL_SYMLINK_NAME    L"\\DosDevices\\PiaWfpCalloutControl"
#define PIA_CONTROL_WIN32_NAME      L"\\\\.\\PiaWfpCalloutControl"

// Version of this interface.  Incompatible changes must increment it.
#define PIA_CONTROL_VERSION 1

#define PIA_CONTROL_CODE(n) \
    CTL_CODE(FILE_DEVICE_NETWORK, 0x800 + (n), METHOD_BUFFERED, \
             FILE_READ_ACCESS | FILE_WRITE_ACCESS)

// Out: PIA_CONTROL_STATUS
#define IOCTL_PIA_GET_STATUS        PIA_CONTROL_CODE(0)
// In: PIA_RULES_HEADER, rules, and paths.  Out: PIA_RULES_RESULT
#define IOCTL_PIA_SET_RULES         PIA_CONTROL_CODE(1)
// In: PIA_PROCESS_DECISION
#define IOCTL_PIA_SET_PROCESS       PIA_CONTROL_CODE(2)
// Out: array of PIA_UNDECIDED_PROCESS.  Completes when there is at least one
// undecided process that hasn't been returned since the device was opened.
#define IOCTL_PIA_WAIT_UNDECIDED    PIA_CONTROL_CODE(3)

// The driver is notified of each new process before it can run
#define PIA_CONTROL_FLAG_TRACKING   0x00000001u
// The "protect" callouts are registered
#define PIA_CONTROL_FLAG_PROTECT    0x00000002u

typedef struct _PIA_CONTROL_STATUS
{
    UINT32 version;             // PIA_CONTROL_VERSION
    UINT32 flags;               // PIA_CONTROL_FLAG_*
    UINT64 generation;          // Current rules; 0 if none were ever set
    UINT32 ruleCount;
    UINT32 restrictedCount;     // Includes undecided processes
    UINT32 undecidedCount;
    UINT32 deniedProcesses;     // Couldn't be tracked (no memory), not started
    UINT32 blockedConnections;
    UINT32 missingProcessIds;   // Classifications that had no process ID
} PIA_CONTROL_STATUS;

// "Only VPN"
#define PIA_RULE_VPN_ONLY   1u
// Any other rule.  A process matching this rule isn't restricted even if it's
// created by a restricted process.
#define PIA_RULE_OTHER      2u

#define PIA_MAX_RULES       1024u

// SET_RULES: this header, ruleCount PIA_RULE structures, then the paths
typedef struct _PIA_RULES_HEADER
{
    UINT32 version;             // PIA_CONTROL_VERSION
    UINT32 ruleCount;
} PIA_RULES_HEADER;

typedef struct _PIA_RULE
{
    UINT32 type;                // PIA_RULE_*
    UINT32 pathOffset;          // From the beginning of the header, in bytes
    UINT32 pathLength;          // In bytes, no terminator
} PIA_RULE;

typedef struct _PIA_RULES_RESULT
{
    UINT64 generation;          // Identifies these rules in PIA_PROCESS_DECISION
} PIA_RULES_RESULT;

#define PIA_DECISION_UNRESTRICTED   1u
#define PIA_DECISION_VPN_ONLY       2u

typedef struct _PIA_PROCESS_DECISION
{
    UINT64 generation;          // Rejected if the rules have changed since
    UINT64 createTime;          // Rejected if the process ID was reused
    UINT32 processId;
    UINT32 ruleIndex;           // For PIA_DECISION_VPN_ONLY
    UINT32 decision;            // PIA_DECISION_*
    UINT32 reserved;            // 0
} PIA_PROCESS_DECISION;

typedef struct _PIA_UNDECIDED_PROCESS
{
    UINT64 generation;
    UINT64 createTime;
    UINT32 processId;
    UINT32 parentProcessId;
    UINT32 ruleIndex;           // Rule of the restricted process that created it
    UINT32 reserved;
} PIA_UNDECIDED_PROCESS;

#endif
