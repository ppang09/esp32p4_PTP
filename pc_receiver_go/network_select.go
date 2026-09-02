package main

import (
	"errors"
	"net"
)

type routeDialer func(network, address string) (net.Conn, error)

func selectRouteLocalIPv4WithDial(p4IPv4 string, dial routeDialer) (string, error) {
	p4 := net.ParseIP(p4IPv4)
	if !usableUnicastIPv4(p4) {
		return "", errors.New("P4가 유효한 IPv4 주소를 제공하지 않았습니다")
	}
	conn, err := dial("udp4", net.JoinHostPort(p4.To4().String(), "9"))
	if err != nil {
		return "", err
	}
	defer conn.Close()
	local, ok := conn.LocalAddr().(*net.UDPAddr)
	if !ok || !usableUnicastIPv4(local.IP) {
		return "", errors.New("P4 경로에 사용할 PC IPv4를 판별하지 못했습니다")
	}
	return local.IP.To4().String(), nil
}

func selectRouteLocalIPv4(p4IPv4 string) (string, error) {
	return selectRouteLocalIPv4WithDial(p4IPv4, net.Dial)
}
