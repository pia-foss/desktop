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
#line SOURCE_FILE("wireguardservicebackend.cpp")

#include "wireguardservicebackend.h"
#include "wg_service_cli_task.h"
#include <kapps_core/src/configwriter.h>
#include <common/src/builtin/path.h>
#include <common/src/exec.h>
#include "win_servicestate.h"
#include "../../extras/installer/win/service_inl.h"
#include <common/src/win/win_util.h>
#include "win_daemon.h" // WinNetworkAdapter
#include <kapps_core/src/win/win_error.h>
#include <QElapsedTimer>
#include <QLocalSocket>
#include <QTimer>

#include <WS2tcpip.h>   // inet_pton()
#pragma comment(lib, "ws2_32.lib")

// Firewall notes:
//
// On Windows, the Wireguard embeddable-dll-service normally creates its own
// firewall rules.  We can't rely on them for PIA, because the PIA killswitch
// may remain engaged when the Wireguard service isn't running (during
// connection loss, etc.), and Wireguard's rules are incompatible with PIA
// features such as killswitch settings, Use Existing DNS, Allow LAN, split
// tunnel, etc.
//
// We avoid most of Wireguard's firewall rules:
// - We apply the allowed IPs as 0/1 and 128/1 instead of 0/0, which avoids the
//   killswitch rules (they're incompatible with PIA features such as KS,
//   Allow LAN)
// - We don't pass DNS servers to Wireguard, so it doesn't create DNS server
//   rules.  (PIA applies DNS itself, it just calls netsh, which is all
//   Wireguard does anyway.)
//
// Wireguard still creates a few rules but they're in its own WFP sublayer
// (with sublayer weight 0), and they are all permit rules, so they have no
// effect.  (It creates "permit all on TUN" and "permit Wireguard service" rules
// for both IPv4 and IPv6.)
//
// (In WFP, generally traffic must be allowed or ignored in each sublayer to be
// allowed - a block in any sublayer overrides a permit in any other sublayer.
// Since the Wireguard sublayer contains only "permit" rules, it has no effect.
// This ignores "hard permit" and "veto" actions, but those generally only apply
// when callout drivers are in use.)

namespace
{
    // Timeout for service shutdown during initial cleanup.
    // The only effect of this is just to abandon tasks and trace the timeout,
    // since we already told SCM to shut down the service.
    const std::chrono::seconds cleanupTimeout{40};

    // When starting or stopping Wireguard, this WinServiceState is used to
    // monitor the state of the service.
    //
    // It's initially created the first time we try to start/stop the service,
    // which occurs when Wireguard cleanup occurs at daemon startup.
    //
    // If we need to start/stop the service at any time, but the WinServiceState
    // has reached the Deleted state, it's re-created to try to reopen the
    // service.
    nullable_t<WinServiceState> &wgServiceState(const wchar_t *serviceName)
    {
        // These are function local statics to ensure they're destroyed before
        // the statics used by the logger; WinServiceState traces during
        // destruction.
        static nullable_t<WinServiceState> pNtServiceState;
        static nullable_t<WinServiceState> pAmneziaServiceState;
        return (0 == ::wcscmp(serviceName, g_amneziaServiceParams.pName))
            ? pAmneziaServiceState : pNtServiceState;
    }

    void openWgServiceState(const wchar_t *serviceName)
    {
        auto &pWgServiceState = wgServiceState(serviceName);
        if(!pWgServiceState || pWgServiceState->lastState() == WinServiceState::State::Deleted)
        {
            qInfo() << "WireGuard service wasn't open, open it now";
            pWgServiceState.clear();
            pWgServiceState.emplace(std::wstring{serviceName});
        }
    }

    // Write an IPv4 address
    kapps::core::ConfigWriter &operator<<(kapps::core::ConfigWriter &w, const in_addr &addr4)
    {
        char address[INET_ADDRSTRLEN]{};
        if(!::inet_ntop(AF_INET, &addr4, address, sizeof(address)))
        {
            // Not possible - only fails due to invalid family or buffer
            // length
            Q_ASSERT(false);
        }
        w << address;
        return w;
    }

    // Write a WG peer endpoint
    kapps::core::ConfigWriter &operator<<(kapps::core::ConfigWriter &w, const decltype(wg_peer::endpoint) &endpoint)
    {
        switch(endpoint.addr.sa_family)
        {
            case AF_INET:
                w << endpoint.addr4.sin_addr << ':' << ntohs(endpoint.addr4.sin_port);
                break;
            case AF_INET6:
                // Not implemented - not used by PIA
                // Fall through
            default:
                qWarning() << "Endpoint family not implemented:" << endpoint.addr.sa_family;
                w.invalidate();
                break;
        }
        return w;
    }

    // Write a WG allowed IP
    kapps::core::ConfigWriter &operator<<(kapps::core::ConfigWriter &w, const wg_allowedip &ip)
    {
        switch(ip.family)
        {
            case AF_INET:
                w << ip.ip4 << '/' << ip.cidr;
                break;
            case AF_INET6:
                // Not implemented - not used by PIA
                // Fall through
            default:
                qWarning() << "Allowed IP family not implemented:" << ip.family;
                w.invalidate();
                break;
        }
        return w;
    }

    kapps::core::ConfigWriter &operator<<(kapps::core::ConfigWriter &w, const QString &str)
    {
        w << str.toStdString();
        return w;
    }

    // Task to connect to the AmneziaWG service's UAPI named pipe.
    //
    // Connecting to a named pipe can fail in a 'busy' state if the server has
    // accepted a connection but has not called ConnectNamedPipe() again yet.
    // Rather than blocking in WaitNamedPipe(), retry after 100ms.  An overall
    // timeout can be applied with Async::timeout().  Other errors are not
    // retried.
    class WinLocalSocketTask : public Task<std::shared_ptr<QLocalSocket>>
    {
        Q_OBJECT
        CLASS_LOGGING_CATEGORY("winlocalsockettask")

    public:
        explicit WinLocalSocketTask(QString path)
            : _path{std::move(path)}, _attempts{0}
        {
            _totalTime.start();
            connect();
        }

    private:
        void connect();

    private:
        QString _path;
        QElapsedTimer _totalTime;
        unsigned _attempts;
    };

    void WinLocalSocketTask::connect()
    {
        Q_ASSERT(isPending());

        auto keepAlive = sharedFromThis();

        ++_attempts;

        // QLocalSocket expects an overlapped socket handle
        HANDLE socket = ::CreateFile(qstringWBuf(_path),
                                     GENERIC_READ|GENERIC_WRITE,
                                     0,
                                     nullptr,
                                     OPEN_EXISTING,
                                     FILE_FLAG_OVERLAPPED,
                                     nullptr);
        if(socket && socket != INVALID_HANDLE_VALUE)
        {
            auto pLocalSocket = std::make_shared<QLocalSocket>();
            bool openSuccess = pLocalSocket->setSocketDescriptor(reinterpret_cast<qintptr>(socket));
            Q_ASSERT(openSuccess);
            resolve(std::move(pLocalSocket));
            return;
        }

        kapps::core::WinErrTracer connectError{::GetLastError()};
        if(connectError.code() != ERROR_PIPE_BUSY)
        {
            qWarning() << "Failed to connect to pipe" << _path << "after"
                << _attempts << "attempts -" << traceMsec(_totalTime.elapsed())
                << connectError;
            reject({HERE, Error::Code::WireguardNotResponding});
            return;
        }

        qWarning() << "Pipe" << _path << "busy after" << _attempts
            << "attempts -" << traceMsec(_totalTime.elapsed())
            << "wait and try again";
        QTimer::singleShot(100, this, &WinLocalSocketTask::connect);
    }

    // Task to locate the WireGuard-NT interface created by the WireGuard
    // service
    class WgInterfaceTask : public Task<std::shared_ptr<NetworkAdapter>>
    {
        Q_OBJECT

    public:
        WgInterfaceTask(Path serviceExecutable)
            : _serviceExecutable{std::move(serviceExecutable)}
        {
            connect(&WinInterfaceMonitor::instance(), &WinInterfaceMonitor::configChanged,
                    this, &WgInterfaceTask::checkInterface);
            checkInterface();
        }

    private:
        Path _serviceExecutable;
        // Check for the interface, resolve if it exists
        void checkInterface()
        {
            if(!isPending())
                return; // Already finished, nothing to do

            auto keepAlive = sharedFromThis();

            int findResult = Exec::cmd(_serviceExecutable,
                                       {QStringLiteral("/findinterface"),
                                        WireguardBackend::interfaceName,
                                        Path::WireguardInterfaceFile});
            // Not finding the device is normal, it likely just hasn't been
            // created yet.
            if(findResult == 2)
                return; // Output traced from /findinterface

            // Any other error is unexpected
            if(findResult != 0)
            {
                qWarning() << "Attempt to find interface returned error" << findResult;
                return;
            }

            // Read the LUID from the interface file
            QFile itfFile{Path::WireguardInterfaceFile};
            if(!itfFile.open(QIODevice::ReadOnly))
            {
                qWarning() << "Interface file could not be opened";
                return;
            }

            enum { NameLen = 20 };  // Max length for a 64-bit integer as a string
            char itfLuidBuf[NameLen]{};
            qint64 read = itfFile.read(itfLuidBuf, NameLen);
            if(read <= 0)
            {
                qWarning() << "Failed to read interface LUID from file -"
                    << read << "-" << itfFile.errorString();
                return;
            }

            auto luidStr = QString::fromUtf8(itfLuidBuf, read);
            // Parse the unsigned 64-bit value - 0 isn't a valid LUID, so no
            // need to pass an explicit OK flag.
            auto luid = luidStr.toULongLong();
            if(!luid)
            {
                qWarning() << "Failed to parse interface LUID"
                    << luidStr;
                return;
            }

            auto pAdapter = WinInterfaceMonitor::getAdapterForLuid(luid);
            if(pAdapter)
            {
                qInfo() << "Found adapter" << *pAdapter;
                qInfo() << "==================================================================";
                qInfo() << "== Adapter LUID:" << luid;
                qInfo() << "==================================================================";
                resolve(std::move(pAdapter));
            }
        }
    };
}

bool WireguardServiceBackend::_doingInitialCleanup{false};

void WireguardServiceBackend::cleanFile(const Path &file, const QString &traceName)
{
    // Remove a stale config file if it existed
    if(QFile::remove(file))
    {
        qWarning() << "Removed leftover" << traceName << "file" << file;
    }
    // We couldn't remove the file; if it's not there this is normal.  (This is
    // a filesystem race, but it only affects tracing.)
    else if(QFile::exists(file))
    {
        qWarning() << "Can't remove leftover" << traceName << "file" << file;
    }
    else
    {
        qInfo() << "No leftover" << traceName << "file to remove -" << file;
    }
}

Async<void> WireguardServiceBackend::asyncCleanup(const wchar_t *serviceName)
{
    cleanFile(Path::WireguardConfigFile, QStringLiteral("config"));
    cleanFile(Path::WireguardInterfaceFile, QStringLiteral("interface"));

    // Stop the service if it is running, then attempt to clean up
    openWgServiceState(serviceName);
    Q_ASSERT(wgServiceState(serviceName));  // Postcondition of openWgServiceState()
    TraceStopwatch stopwatch{"Stopping WireGuard"};
    return wgServiceState(serviceName)->stopIfRunning();
}

void WireguardServiceBackend::cleanup()
{
    // Should only be called once at startup
    if(_doingInitialCleanup)
    {
        qWarning() << "Already doing initial cleanup";
        return;
    }

    _doingInitialCleanup = true;
    // Stop both services if either was running.  This is asynchronous, just fire
    // and forget - even if we try to connect before the state change completes,
    // the start request will be properly serialized with the start (it could
    // still fail if the service is stuck stopping, which we handle as a normal
    // failure).
    //
    // Like startService(), this can still block for up to 30 seconds if SCM is
    // busy, which will just block the daemon.
    return asyncCleanup(g_wireguardServiceParams.pName)
        .timeout(cleanupTimeout)
        ->next([](const Error &err)
        {
            return asyncCleanup(g_amneziaServiceParams.pName).timeout(cleanupTimeout);
        })
        ->next([](const Error &err)
        {
            // Both the WireGuard-NT interface and the AmneziaWG Wintun adapter
            // are removed when their service stops, so the stops requested
            // above are all the interface cleanup needed.

            _doingInitialCleanup = false;
            qInfo() << "WireGuard initial cleanup finished";
        })
        ->runUntilFinished();
}

WireguardServiceBackend::WireguardServiceBackend(bool amnezia)
    : _amnezia{amnezia}
{
}

WireguardServiceBackend::~WireguardServiceBackend()
{
    // This backend doesn't have any state of its own; shutdown() issues the
    // request to stop the service since it is asynchronous.
}

const wchar_t *WireguardServiceBackend::serviceName() const
{
    return _amnezia ? g_amneziaServiceParams.pName : g_wireguardServiceParams.pName;
}

Path WireguardServiceBackend::serviceExecutable() const
{
    return _amnezia ? Path::AmneziaServiceExecutable : Path::WireguardServiceExecutable;
}

QString WireguardServiceBackend::amneziaPipePath()
{
    // amneziawg-go exposes the standard WireGuard UAPI on this pipe.  The
    // prefix is AmneziaWG, not WireGuard.
    return QStringLiteral(R"(\\.\pipe\ProtectedPrefix\Administrators\AmneziaWG\%1)")
        .arg(interfaceName);
}

auto WireguardServiceBackend::createInterface(wg_device &wgDev,
                                              const std::optional<AmneziaObfuscation> &obfuscation,
                                              const QPair<QHostAddress, int> &peerIpNet)
    -> Async<std::shared_ptr<NetworkAdapter>>
{
    // The backend must match the endpoint.  WireGuard-NT cannot apply Amnezia
    // parameters, and the AmneziaWG service must not be used for a plain
    // endpoint.  Refuse rather than silently writing a config that would only
    // fail later as a hard-to-diagnose handshake timeout.
    if(obfuscation.has_value() != _amnezia)
    {
        qWarning() << "Obfuscation mismatch - endpoint obfuscated:"
                   << obfuscation.has_value() << "backend amnezia:" << _amnezia;
        return Async<std::shared_ptr<NetworkAdapter>>::reject({HERE, Error::Code::WireguardCreateDeviceFailed});
    }

    if(_doingInitialCleanup)
    {
        qWarning() << "Cannot connect to WireGuard yet, initial cleanup is still occurring";
        return Async<std::shared_ptr<NetworkAdapter>>::reject({HERE, Error::Code::WireguardCreateDeviceFailed});
    }

    // Write the config file
    {
        kapps::core::ConfigWriter conf{Path::WireguardConfigFile};
        auto endl{conf.endl};

        conf << "[Interface]" << endl;
        conf << "Address = " << peerIpNet.first.toString().toStdString() << "/" << peerIpNet.second << endl;

        // Unimplemented/ignored flags:
        // - WGDEVICE_REPLACE_PEERS - no effect, this is initial configuration
        // - WGDEVICE_HAS_PUBLIC_KEY - specify private key instead
        // - WGDEVICE_HAS_FWMARK - not applicable on Windows
        Q_ASSERT(!(wgDev.flags & WGDEVICE_HAS_PUBLIC_KEY));
        Q_ASSERT(!(wgDev.flags & WGDEVICE_HAS_FWMARK));
        if(wgDev.flags & WGDEVICE_HAS_PRIVATE_KEY)
            conf << "PrivateKey = " << wgKeyToB64(wgDev.private_key).toStdString() << endl;

        if(wgDev.flags & WGDEVICE_HAS_LISTEN_PORT)
            conf << "ListenPort = " << wgDev.listen_port << endl;

        if(obfuscation.has_value())
        {
            // AmneziaWG obfuscation parameters, passed through by the service
            // to amneziawg-go's UAPI.  WireGuard-NT has no equivalent.
            const auto &obf = obfuscation.value();
            conf << "Jc = " << obf.junkCount << endl;
            conf << "Jmin = " << obf.junkMinSize << endl;
            conf << "Jmax = " << obf.junkMaxSize << endl;
            conf << "S1 = " << obf.initSeed1 << endl;
            conf << "S2 = " << obf.initSeed2 << endl;
            conf << "H1 = " << obf.headerChecksum1 << endl;
            conf << "H2 = " << obf.headerChecksum2 << endl;
            conf << "H3 = " << obf.headerChecksum3 << endl;
            conf << "H4 = " << obf.headerChecksum4 << endl;
        }

        conf << endl; // Blank line; just for readability

        for(const wg_peer *pPeer = wgDev.first_peer; pPeer; pPeer = pPeer->next_peer)
        {
            conf << "[Peer]" << endl;
            // Unimplemented/ignored flags:
            // - WGPEER_REMOVE_ME - does not make sense in initial config
            // - WGPEER_REPLACE_ALLOWEDIPS - no effect; initial config
            Q_ASSERT(!(pPeer->flags & WGPEER_REMOVE_ME));

            conf << "Endpoint = " << pPeer->endpoint << endl;

            if(pPeer->flags & WGPEER_HAS_PUBLIC_KEY)
            {
                conf << "PublicKey = " << wgKeyToB64(pPeer->public_key).toStdString() << endl;

                // PIA does not use preshared keys, so this writes an all-zero
                // PSK, which WireGuard treats the same as "no preshared key".
                conf << "PresharedKey = " << wgKeyToB64(pPeer->preshared_key).toStdString() << endl;
            }

            if(pPeer->flags & WGPEER_HAS_PERSISTENT_KEEPALIVE_INTERVAL)
            {
                conf << "PersistentKeepalive = "
                    << pPeer->persistent_keepalive_interval << endl;
            }

            conf << "AllowedIPs =";
            char delim = ' ';
            for(const wg_allowedip *pIp = pPeer->first_allowedip; pIp; pIp = pIp->next_allowedip)
            {
                conf << delim;

                // We don't want the Wireguard service to create killswitch WFP
                // rules, we do that ourselves.  Pass 0/0 as 0/1, 128/1 instead.
                if(pIp->family == AF_INET && pIp->ip4.s_addr == 0 && pIp->cidr == 0)
                    conf << "0.0.0.0/1,128.0.0.0/1";
                else
                    conf << *pIp;
                delim = ',';
            }

            conf << endl;
        }

        if(conf.invalid())
        {
            qWarning() << "Could not create config file for WireGuard device";
            return Async<std::shared_ptr<NetworkAdapter>>::reject({HERE, Error::Code::WireguardCreateDeviceFailed});
        }
    }

    // Capture value copies before async continuations so cancelling or timing
    // out createInterface() cannot dereference a destroyed backend.
    const wchar_t *svcName = serviceName();
    const wchar_t *otherSvcName = _amnezia ? g_wireguardServiceParams.pName
                                           : g_amneziaServiceParams.pName;
    const Path svcExe = serviceExecutable();

    // Ensure both services are stopped (starting with the other backend if we
    // switched modes) so neither holds onto the wgpia0 adapter name.
    openWgServiceState(otherSvcName);
    Q_ASSERT(wgServiceState(otherSvcName));
    TraceStopwatch stopwatch{"Stopping WireGuard if it was running"};
    return wgServiceState(otherSvcName)->stopIfRunning()
        ->next([svcName](const Error &err)
        {
            openWgServiceState(svcName);
            Q_ASSERT(wgServiceState(svcName));
            return wgServiceState(svcName)->stopIfRunning();
        })
        ->next([svcName](const Error &err)
        {
            // Start the service asynchronously.  However, it is still possible for
            // StartServiceW() to block for up to 30 seconds if SCM is busy.  If that
            // happens, we let it block the daemon.  We could put this on a worker
            // thread, but then start/stop controls would just queue up on the worker
            // thread, which is not much better.
            TraceStopwatch stopwatch{"Starting WireGuard"};
            openWgServiceState(svcName);
            Q_ASSERT(wgServiceState(svcName)); // Postcondition of openWgServiceState()
            return wgServiceState(svcName)->startService();
        })
        ->next([svcExe](const Error &err) -> Async<std::shared_ptr<NetworkAdapter>>
        {
            // Remove the config file, prevent the user from accidentally
            // starting the service with stale configuration
            if(QFile::remove(Path::WireguardConfigFile))
                qInfo() << "Removed" << Path::WireguardConfigFile;
            else
                qWarning() << "Unable to remove" << Path::WireguardConfigFile;

            if(err)
            {
                // Startup failed, reject with a more specific error
                qWarning() << "Couldn't start WireGuard service:" << err;
                return Async<std::shared_ptr<NetworkAdapter>>::reject({HERE, Error::Code::WireguardCreateDeviceFailed});
            }

            // The service was started.  The interface doesn't show up
            // immediately though, the service signals that it has started
            // before creating the interface to avoid SCM deadlocks.
            qInfo() << "WireGuard started, find the tunnel interface";
            return Async<WgInterfaceTask>::create(svcExe);
        });
}

auto WireguardServiceBackend::getStatus() -> Async<WgDevPtr>
{
    if(_amnezia)
    {
        // The AmneziaWG service speaks the WireGuard userspace IPC protocol on
        // its named pipe.  It allows one request per connection, so each stat
        // poll opens a new connection.
        return Async<WinLocalSocketTask>::create(amneziaPipePath())
            ->then([](const std::shared_ptr<QLocalSocket> &pSocket)
            {
                Q_ASSERT(pSocket);  // Postcondition of WinLocalSocketTask
                return Async<WireguardDeviceStatusTask>::create(pSocket);
            })
            ->then([](const std::shared_ptr<WgDevStatus> &pDev)
            {
                Q_ASSERT(pDev); // Postcondition of WireguardDeviceStatusTask
                return WgDevPtr{pDev, &pDev->device()};
            });
    }

    // Retrieve the status from the service executable's /getconfig command
    // (JSON output)
    return Async<WgServiceCliTask>::create(interfaceName)
        ->then([](const std::shared_ptr<WgDevStatus> &pDev)
        {
            Q_ASSERT(pDev); // Postcondition of WgServiceCliTask
            // Return an aliased shared pointer to the wg_device
            return WgDevPtr{pDev, &pDev->device()};
        });
}

Async<void> WireguardServiceBackend::shutdown()
{
    return asyncCleanup(serviceName());
}

#include "wireguardservicebackend.moc"
