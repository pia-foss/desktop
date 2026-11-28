/* SPDX-License-Identifier: MIT
 *
 * Copyright (C) 2019-2021 WireGuard LLC. All Rights Reserved.
 * Modifications Copyright (C) 2020 Private Internet Access, Inc.
 *
 * Derived from wireguard-windows/embeddable-dll-service/main.go.  Built as an
 * executable rather than a DLL so the PIA daemon can drive it as a service and
 * query it with /findinterface, /cleaninterface and /dumplog.
 */

package main

import (
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/svc"
	"golang.zx2c4.com/wintun"

	"github.com/amnezia-vpn/amneziawg-windows/conf"
	"github.com/amnezia-vpn/amneziawg-windows/ringlogger"
	"github.com/amnezia-vpn/amneziawg-windows/services"
)

const (
	ExitImproperArgs = -1
	ExitSuccess      = 0
	ExitFindError    = 1
	ExitFindNotFound = 2
	ExitCleanError   = 1
)

func printUsage() {
	log.Printf("Usage:")
	log.Printf("  pia-wgservice.exe [path to conf file] [service name]")
	log.Printf("  pia-wgservice.exe /foreground [path to conf file]")
	log.Printf("  pia-wgservice.exe /dumplog [path to conf file]")
	log.Printf("  pia-wgservice.exe /cleaninterface [ifname]")
	log.Printf("  pia-wgservice.exe /findinterface [ifname] [luidfile]")
}

// The conf file's directory holds PIA's own daemon log; keep the tunnel's
// ringlogger in a subdirectory so it does not clobber data/log.bin.
func presetLogDir(confPath string) error {
	root := filepath.Join(filepath.Dir(confPath), "amneziawg")
	if err := os.MkdirAll(root, 0700); err != nil {
		return err
	}
	conf.PresetRootDirectory(root)
	return nil
}

func loadConf(confPath string) (confStr string, name string, err error) {
	if err := presetLogDir(confPath); err != nil {
		return "", "", err
	}
	name, err = conf.NameFromPath(confPath)
	if err != nil {
		return "", "", err
	}
	data, err := os.ReadFile(confPath)
	if err != nil {
		return "", "", err
	}
	return string(data), name, nil
}

func runTunnel(confPath string, serviceName string, foreground bool) int {
	confStr, name, err := loadConf(confPath)
	if err != nil {
		log.Printf("Unable to load config %s: %v", confPath, err)
		return ExitImproperArgs
	}
	// PIA generates an ephemeral keypair on every connect; keep the adapter
	// GUID fixed to the interface name so Windows reuses one NLA profile.
	UseFixedGUIDInsteadOfDeterministic = true

	if foreground {
		// Run the service handler directly, without the SCM.  Logs still go to
		// the ringlogger; read them back with /dumplog.
		changes := make(chan svc.Status, 16)
		requests := make(chan svc.ChangeRequest, 16)
		go func() {
			for status := range changes {
				log.Printf("service state: %d", status.State)
			}
		}()
		service := &tunnelService{ConfString: confStr, TunnelName: name}
		service.Execute(nil, requests, changes)
		return ExitSuccess
	}

	if serviceName == "" {
		serviceName, err = services.ServiceNameOfTunnel(name)
		if err != nil {
			log.Printf("Unable to determine service name: %v", err)
			return ExitImproperArgs
		}
	}
	// The SCM service name and the tunnel name are distinct: the tunnel name
	// selects the Wintun adapter and the UAPI pipe, so it must stay "wgpia0".
	if err := svc.Run(serviceName, &tunnelService{ConfString: confStr, TunnelName: name}); err != nil {
		log.Printf("Service run error: %v", err)
		return ExitImproperArgs
	}
	return ExitSuccess
}

func dumpLogs(confPath string) int {
	if err := presetLogDir(confPath); err != nil {
		log.Printf("Unable to open log dir for %s: %v", confPath, err)
		return ExitImproperArgs
	}
	if err := ringlogger.DumpTo(os.Stdout, false); err != nil {
		log.Printf("Error dumping logs: %v", err)
		return ExitImproperArgs
	}
	return ExitSuccess
}

// Wintun 0.14 reports a missing adapter as ERROR_NOT_FOUND; older in-tree
// wrappers used ERROR_OBJECT_NOT_FOUND.  The daemon polls on ExitFindNotFound,
// so both must map to it.
func adapterNotFound(err error) bool {
	return errors.Is(err, windows.ERROR_NOT_FOUND) || errors.Is(err, windows.ERROR_OBJECT_NOT_FOUND)
}

func findInterface(name string, luidFile string) int {
	itf, err := wintun.OpenAdapter(name)
	if err != nil {
		if adapterNotFound(err) {
			log.Printf("interface not found")
			return ExitFindNotFound
		}
		log.Printf("error finding interface: %s", err)
		return ExitFindError
	}
	defer itf.Close()

	luidStr := fmt.Sprintf("%d", itf.LUID())
	log.Printf("interface: %s", luidStr)
	if err := os.WriteFile(luidFile, []byte(luidStr), 0600); err != nil {
		log.Printf("error writing file: %s", err)
		return ExitFindError
	}
	return ExitSuccess
}

func cleanInterface(name string) int {
	itf, err := wintun.OpenAdapter(name)
	if err != nil {
		if adapterNotFound(err) {
			fmt.Printf("success: did not exist")
			return ExitSuccess
		}
		fmt.Printf("error: (finding) %s", err)
		return ExitCleanError
	}
	// WintunCloseAdapter removes the adapter once its last handle is gone.
	if err := itf.Close(); err != nil {
		fmt.Printf("error: (deleting) %s", err)
		return ExitCleanError
	}
	fmt.Printf("success: deleted")
	return ExitSuccess
}

func mainWithRet() int {
	if len(os.Args) < 2 {
		printUsage()
		return ExitImproperArgs
	}

	switch cmd := os.Args[1]; cmd {
	case "/dumplog":
		if len(os.Args) != 3 {
			printUsage()
			return ExitImproperArgs
		}
		return dumpLogs(os.Args[2])
	case "/findinterface":
		if len(os.Args) != 4 {
			printUsage()
			return ExitImproperArgs
		}
		return findInterface(os.Args[2], os.Args[3])
	case "/cleaninterface":
		if len(os.Args) != 3 {
			printUsage()
			return ExitImproperArgs
		}
		return cleanInterface(os.Args[2])
	case "/foreground":
		if len(os.Args) != 3 {
			printUsage()
			return ExitImproperArgs
		}
		return runTunnel(os.Args[2], "", true)
	default:
		if len(os.Args) > 3 {
			printUsage()
			return ExitImproperArgs
		}
		serviceName := ""
		if len(os.Args) == 3 {
			serviceName = os.Args[2]
		}
		return runTunnel(cmd, serviceName, false)
	}
}

func main() {
	os.Exit(mainWithRet())
}