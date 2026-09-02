//go:build windows

package main

import (
	"io"
	"testing"
)

type timeoutThenDataPort struct {
	reads int
}

func (port *timeoutThenDataPort) Read(buffer []byte) (int, error) {
	port.reads++
	if port.reads == 1 {
		return 0, io.EOF
	}
	return copy(buffer, "P4PV"), nil
}

func (*timeoutThenDataPort) Write(buffer []byte) (int, error) { return len(buffer), nil }
func (*timeoutThenDataPort) Close() error                     { return nil }

func TestWindowsSerialPortTreatsEmptyTimedReadAsTimeout(t *testing.T) {
	port := &windowsSerialPort{file: &timeoutThenDataPort{}}
	buffer := make([]byte, 4)
	if count, err := port.Read(buffer); count != 0 || err != nil {
		t.Fatalf("timed read = (%d, %v), want (0, nil)", count, err)
	}
	if count, err := port.Read(buffer); count != 4 || err != nil || string(buffer) != "P4PV" {
		t.Fatalf("next read = (%d, %v, %q), want (4, nil, P4PV)", count, err, buffer)
	}
}
