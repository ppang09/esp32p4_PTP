package main

import (
	"bufio"
	"net"
	"time"
)

type idleTimeoutConn struct {
	net.Conn
	timeout time.Duration
}

func newIdleTimeoutConn(conn net.Conn, timeout time.Duration) net.Conn {
	return &idleTimeoutConn{Conn: conn, timeout: timeout}
}

func (conn *idleTimeoutConn) Read(buffer []byte) (int, error) {
	if err := conn.Conn.SetReadDeadline(time.Now().Add(conn.timeout)); err != nil {
		return 0, err
	}
	return conn.Conn.Read(buffer)
}

func (conn *idleTimeoutConn) Write(buffer []byte) (int, error) {
	if err := conn.Conn.SetWriteDeadline(time.Now().Add(conn.timeout)); err != nil {
		return 0, err
	}
	return conn.Conn.Write(buffer)
}

type bufferedReadConn struct {
	net.Conn
	reader *bufio.Reader
}

func (conn *bufferedReadConn) Read(buffer []byte) (int, error) {
	return conn.reader.Read(buffer)
}
