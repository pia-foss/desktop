module github.com/amnezia-vpn/amneziawg-windows

go 1.24.4

require (
	github.com/amnezia-vpn/amneziawg-go v0.2.13
	golang.org/x/crypto v0.42.0
	golang.org/x/sys v0.36.0
	golang.org/x/text v0.29.0
	golang.zx2c4.com/wintun v0.0.0-20230126152724-0fa3db229ce2
)

require (
	github.com/tevino/abool v1.2.0 // indirect
	go.uber.org/atomic v1.11.0 // indirect
	golang.org/x/net v0.44.0 // indirect
)

replace golang.zx2c4.com/wintun => ./third_party/wintun
