package main

import (
	"io"
	"net"
	"testing"
	"time"
)

type deadlineTrackingConn struct {
	readDeadlines  []time.Time
	writeDeadlines []time.Time
}

func (conn *deadlineTrackingConn) Read(buffer []byte) (int, error) {
	buffer[0] = 0x42
	return 1, nil
}

func (conn *deadlineTrackingConn) Write(buffer []byte) (int, error) {
	return len(buffer), nil
}

func (conn *deadlineTrackingConn) Close() error                { return nil }
func (conn *deadlineTrackingConn) LocalAddr() net.Addr         { return testAddr("local") }
func (conn *deadlineTrackingConn) RemoteAddr() net.Addr        { return testAddr("remote") }
func (conn *deadlineTrackingConn) SetDeadline(time.Time) error { return nil }
func (conn *deadlineTrackingConn) SetReadDeadline(value time.Time) error {
	conn.readDeadlines = append(conn.readDeadlines, value)
	return nil
}
func (conn *deadlineTrackingConn) SetWriteDeadline(value time.Time) error {
	conn.writeDeadlines = append(conn.writeDeadlines, value)
	return nil
}

type testAddr string

func (address testAddr) Network() string { return "test" }
func (address testAddr) String() string  { return string(address) }

func TestIdleTimeoutRefreshesForEveryReadAndWrite(t *testing.T) {
	underlying := &deadlineTrackingConn{}
	conn := newIdleTimeoutConn(underlying, 30*time.Second)

	if _, err := conn.Read(make([]byte, 1)); err != nil && err != io.EOF {
		t.Fatal(err)
	}
	if _, err := conn.Read(make([]byte, 1)); err != nil && err != io.EOF {
		t.Fatal(err)
	}
	if _, err := conn.Write([]byte("ACK")); err != nil {
		t.Fatal(err)
	}

	if len(underlying.readDeadlines) != 2 {
		t.Fatalf("read deadline refreshes = %d, want 2", len(underlying.readDeadlines))
	}
	if len(underlying.writeDeadlines) != 1 {
		t.Fatalf("write deadline refreshes = %d, want 1", len(underlying.writeDeadlines))
	}
	for _, deadline := range append(underlying.readDeadlines, underlying.writeDeadlines...) {
		remaining := time.Until(deadline)
		if remaining < 29*time.Second || remaining > 31*time.Second {
			t.Fatalf("deadline remaining = %s, want about 30s", remaining)
		}
	}
}
