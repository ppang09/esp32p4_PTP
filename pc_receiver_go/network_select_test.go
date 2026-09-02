package main

import (
	"net"
	"testing"
)

type routeProbeConn struct{ net.Conn }

func (routeProbeConn) LocalAddr() net.Addr {
	return &net.UDPAddr{IP: net.ParseIP("192.168.70.10"), Port: 53000}
}

func (routeProbeConn) Close() error { return nil }

func TestSelectRouteLocalIPv4UsesRouteToP4(t *testing.T) {
	var dialedAddress string
	got, err := selectRouteLocalIPv4WithDial("192.168.70.42", func(network, address string) (net.Conn, error) {
		dialedAddress = address
		return routeProbeConn{}, nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if got != "192.168.70.10" || dialedAddress != "192.168.70.42:9" {
		t.Fatalf("local=%q destination=%q", got, dialedAddress)
	}
}
