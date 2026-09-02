//go:build windows

package main

import (
	"context"
	"encoding/hex"
	"os"
	"strings"
	"testing"
	"time"
)

// TestLiveP4Probe is skipped during normal builds. Set P4_PROBE_PORT to run the
// exact Receiver discovery handshake against a connected board.
func TestLiveP4Probe(t *testing.T) {
	port := os.Getenv("P4_PROBE_PORT")
	if port == "" {
		t.Skip("set P4_PROBE_PORT to probe connected hardware")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()
	device, err := probeP4Port(ctx, port)
	if err != nil {
		t.Fatalf("%s probe failed: %v", port, err)
	}
	defer device.Close()
	t.Logf("found %s firmware=%s board=%s on %s", device.Hello.DeviceID, device.Hello.FirmwareVersion, device.Hello.Board, device.PortName)
}

// TestLiveP4Raw captures bytes around one HELLO request. It is intended only
// for diagnosing a connected board and is skipped in normal test runs.
func TestLiveP4Raw(t *testing.T) {
	port := os.Getenv("P4_RAW_PORT")
	if port == "" {
		t.Skip("set P4_RAW_PORT to capture connected hardware output")
	}
	transport, err := openSerialPort(port)
	if err != nil {
		t.Fatal(err)
	}
	defer transport.Close()
	packet, err := encodeProvisionFrame(provisionFrame{Type: provisionTypeHello, RequestID: 1})
	if err != nil {
		t.Fatal(err)
	}
	if err := writeProvisionBytes(transport, packet); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(3 * time.Second)
	buffer := make([]byte, 512)
	var captured []byte
	for time.Now().Before(deadline) {
		count, readErr := transport.Read(buffer)
		if count > 0 {
			captured = append(captured, buffer[:count]...)
		}
		if readErr != nil {
			t.Fatalf("read failed: %v", readErr)
		}
	}
	t.Logf("captured %d bytes\nhex: %s\ntext: %s", len(captured), hex.EncodeToString(captured), strings.ToValidUTF8(string(captured), "?"))
}
