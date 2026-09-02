//go:build !windows

package main

import "errors"

func listSerialPortNames() ([]string, error) {
	return nil, errors.New("USB provisioning COM 검색은 Windows에서만 지원됩니다")
}

func openSerialPort(name string) (provisionReadWriteCloser, error) {
	return nil, errors.New("USB provisioning COM 연결은 Windows에서만 지원됩니다")
}
