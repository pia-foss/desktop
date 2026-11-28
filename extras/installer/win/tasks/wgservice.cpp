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

#include "wgservice.h"
#include "../common.h"
#include "../util.h"
#include "../common_inl.h"
#include "../service_inl.h"
#include "brand.h"
#include "service.h"

#ifdef UNINSTALLER
void UninstallWgServiceTask::execute()
{
    LOG("Uninstalling WireGuard service");
    _listener->setCaption(IDS_CAPTION_UNREGISTERINGSERVICE);

    ServiceStatus status;
    ServiceStatus amneziaStatus;

retry:
    status = uninstallService(g_wireguardServiceParams.pName);
    if (status != ServiceNotInstalled && status != ServiceRebootNeeded)
        UninstallExistingServiceTask::reinstallOnRollback();
    if (status == ServiceRebootNeeded)
        g_rebootAfterInstall = true;
    if (status == ServiceUninstallFailed || status == ServiceTimeout)
    {
        InstallerError::raise(Abort | Retry, IDS_MB_WIREGUARDUNINSTALLFAILED);
        goto retry;
    }

    LOG("Uninstalling AmneziaWG service");
retryAmnezia:
    amneziaStatus = uninstallService(g_amneziaServiceParams.pName);
    if (amneziaStatus != ServiceNotInstalled && amneziaStatus != ServiceRebootNeeded)
        UninstallExistingServiceTask::reinstallOnRollback();
    if (amneziaStatus == ServiceRebootNeeded)
        g_rebootAfterInstall = true;
    if (amneziaStatus == ServiceUninstallFailed || amneziaStatus == ServiceTimeout)
    {
        InstallerError::raise(Abort | Retry, IDS_MB_WIREGUARDUNINSTALLFAILED);
        goto retryAmnezia;
    }
}

void UninstallWgServiceTask::rollback()
{
    // Handled by UninstallExistingServiceTask; invokes restored daemon's
    // "install" command to restore the services from that version.
}
#endif


#ifdef INSTALLER

void InstallWgServiceTask::execute()
{
    LOG("Installing WireGuard service");
    _listener->setCaption(IDS_CAPTION_REGISTERINGSERVICE);

    ServiceStatus status;
    ServiceStatus amneziaStatus;

retry:
    status = installWireguardService(g_wgServicePath.c_str(),
                                     g_daemonDataPath.c_str());

    switch(status)
    {
    case ServiceUpdated:
        // Like InstallServiceTask, let UninstallExistingServiceTask restore the
        // old service(s) on rollback
        UninstallExistingServiceTask::reinstallOnRollback();
        // fallthrough
    case ServiceInstalled:
        break;
    default:
    case ServiceInstallFailed:
    case ServiceUpdateFailed:
        // This error is ignorable; OpenVPN connectivity will still work.
        if (InstallerError::raise(Abort | Retry | Ignore, IDS_MB_WIREGUARDINSTALLFAILED) == Ignore)
            break;
        goto retry;
    case ServiceRebootNeeded:
        InstallerError::abort(IDS_MB_SERVICEREBOOTNEEDED);
    }

    // The AmneziaWG service carries obfuscated WireGuard connections; the
    // WireGuard-NT service installed above cannot apply Amnezia parameters.
    LOG("Installing AmneziaWG service");
retryAmnezia:
    amneziaStatus = installAmneziaService(g_amneziaServicePath.c_str(),
                                          g_daemonDataPath.c_str());

    switch(amneziaStatus)
    {
    case ServiceUpdated:
        UninstallExistingServiceTask::reinstallOnRollback();
        // fallthrough
    case ServiceInstalled:
        return;
    default:
    case ServiceInstallFailed:
    case ServiceUpdateFailed:
        // Ignorable; plain WireGuard and OpenVPN connectivity still work.
        if (InstallerError::raise(Abort | Retry | Ignore, IDS_MB_WIREGUARDINSTALLFAILED) == Ignore)
            return;
        goto retryAmnezia;
    case ServiceRebootNeeded:
        InstallerError::abort(IDS_MB_SERVICEREBOOTNEEDED);
    }
}

void InstallWgServiceTask::rollback()
{
    int result = uninstallService(g_wireguardServiceParams.pName);
    LOG("Rollback WireGuard uninstall returned %d", result);
    result = uninstallService(g_amneziaServiceParams.pName);
    LOG("Rollback AmneziaWG uninstall returned %d", result);
}


#endif
