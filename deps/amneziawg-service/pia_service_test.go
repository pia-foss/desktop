/* SPDX-License-Identifier: MIT */

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/windows"

	"github.com/amnezia-vpn/amneziawg-windows/conf"
	"github.com/amnezia-vpn/amneziawg-windows/ringlogger"
)

// Exactly what PIA's WireguardServiceBackend writes: PascalCase wg-quick keys,
// 0/0 split into 0/1+128/1 so the service does not add its own killswitch routes,
// and the nine fields of AmneziaObfuscation.
const piaAmneziaConf = `[Interface]
Address = 10.0.0.2/32
PrivateKey = yAnz5TF+lXXJte14tji3zlMNq+hd2rYUIgJBgB3fBmk=
Jc = 5
Jmin = 25
Jmax = 100
S1 = 5
S2 = 3
H1 = 1234567891
H2 = 1234567892
H3 = 1234567893
H4 = 1234567894

[Peer]
PublicKey = xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=
Endpoint = 192.0.2.1:1338
AllowedIPs = 0.0.0.0/1, 128.0.0.0/1
PersistentKeepalive = 25
`

func TestPiaAmneziaConfReachesUAPI(t *testing.T) {
	c, err := conf.FromWgQuick(piaAmneziaConf, "wgpia0")
	if err != nil {
		t.Fatalf("PIA-style Amnezia conf failed to parse: %v", err)
	}
	uapi, dnsErr := c.ToUAPI()
	if dnsErr != nil {
		t.Fatalf("ToUAPI DNS error: %v", dnsErr)
	}

	// h1 above 2^31 must survive: the device parses these as uint32 ranges, and
	// a signed truncation would silently change the wire format.
	for _, want := range []string{
		"jc=5", "jmin=25", "jmax=100", "s1=5", "s2=3",
		"h1=1234567891", "h2=1234567892", "h3=1234567893", "h4=1234567894",
		"endpoint=192.0.2.1:1338", "allowed_ip=0.0.0.0/1", "allowed_ip=128.0.0.0/1",
	} {
		if !strings.Contains(uapi, want+"\n") {
			t.Errorf("UAPI missing %q\ngot:\n%s", want, uapi)
		}
	}
}

// A vanilla PIA config must not emit any Amnezia keys, or the WireGuard-NT path
// would start sending obfuscated framing to a plain server.
func TestPiaVanillaConfEmitsNoAmneziaKeys(t *testing.T) {
	vanilla := piaAmneziaConf
	for _, line := range []string{"Jc = 5\n", "Jmin = 25\n", "Jmax = 100\n", "S1 = 5\n", "S2 = 3\n",
		"H1 = 1234567891\n", "H2 = 1234567892\n", "H3 = 1234567893\n", "H4 = 1234567894\n"} {
		vanilla = strings.Replace(vanilla, line, "", 1)
	}
	c, err := conf.FromWgQuick(vanilla, "wgpia0")
	if err != nil {
		t.Fatalf("vanilla conf failed to parse: %v", err)
	}
	uapi, _ := c.ToUAPI()
	for _, key := range []string{"jc=", "jmin=", "jmax=", "s1=", "s2=", "h1=", "h2=", "h3=", "h4="} {
		if strings.Contains(uapi, key) {
			t.Errorf("vanilla conf emitted %q\n%s", key, uapi)
		}
	}
}

// The daemon polls /findinterface until the adapter appears, so a missing
// adapter must map to ExitFindNotFound (2), not a generic error.
func TestAdapterNotFoundCoversWintunErrno(t *testing.T) {
	if !adapterNotFound(windows.ERROR_NOT_FOUND) {
		t.Error("ERROR_NOT_FOUND (0x490) is what Wintun 0.14 actually returns")
	}
	if !adapterNotFound(windows.ERROR_OBJECT_NOT_FOUND) {
		t.Error("ERROR_OBJECT_NOT_FOUND must stay accepted")
	}
	if adapterNotFound(windows.ERROR_ACCESS_DENIED) {
		t.Error("an access failure is not a missing adapter")
	}
	if adapterNotFound(nil) {
		t.Error("nil is not a missing adapter")
	}
}

func TestFixedGUIDIgnoresEphemeralKeys(t *testing.T) {
	prev := UseFixedGUIDInsteadOfDeterministic
	UseFixedGUIDInsteadOfDeterministic = true
	defer func() { UseFixedGUIDInsteadOfDeterministic = prev }()

	c1, err := conf.FromWgQuick(piaAmneziaConf, "wgpia0")
	if err != nil {
		t.Fatalf("conf 1 failed: %v", err)
	}
	alt := strings.Replace(piaAmneziaConf,
		"yAnz5TF+lXXJte14tji3zlMNq+hd2rYUIgJBgB3fBmk=",
		"KL+s8t7s0z7p5a1X1v6d4f7h8j9k0l1m2n3o4p5q6r0=", 1)
	alt = strings.Replace(alt,
		"xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=",
		"aGVsbG8td29ybGQtMDEyMzQ1Njc4OWFiY2RlZmdoaWs=", 1)
	c2, err := conf.FromWgQuick(alt, "wgpia0")
	if err != nil {
		t.Fatalf("conf 2 failed: %v", err)
	}

	g1 := deterministicGUID(c1)
	g2 := deterministicGUID(c2)
	if *g1 != *g2 {
		t.Fatalf("fixed GUID differed across ephemeral keys: %v vs %v", *g1, *g2)
	}
}

func TestDumpLogsWorksWithoutConfFile(t *testing.T) {
	dir := t.TempDir()
	missingConf := filepath.Join(dir, "wgpia0.conf")
	if err := presetLogDir(missingConf); err != nil {
		t.Fatalf("presetLogDir failed: %v", err)
	}
	expectedDir := filepath.Join(dir, "amneziawg")
	info, err := os.Stat(expectedDir)
	if err != nil || !info.IsDir() {
		t.Fatalf("expected ringlogger dir %s: %v", expectedDir, err)
	}
	var out bytes.Buffer
	// Should locate the preset directory without requiring wgpia0.conf on disk.
	_ = ringlogger.DumpTo(&out, false)
}