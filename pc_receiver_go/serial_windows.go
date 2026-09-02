//go:build windows

package main

import (
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"unsafe"
)

const (
	serialBaudRate = 115200
	clrRTS         = 4
	clrDTR         = 6
)

type windowsDCB struct {
	Length    uint32
	BaudRate  uint32
	Flags     uint32
	Reserved  uint16
	XonLim    uint16
	XoffLim   uint16
	ByteSize  byte
	Parity    byte
	StopBits  byte
	XonChar   int8
	XoffChar  int8
	ErrorChar int8
	EofChar   int8
	EvtChar   int8
	Reserved1 uint16
}

type windowsCommTimeouts struct {
	ReadIntervalTimeout         uint32
	ReadTotalTimeoutMultiplier  uint32
	ReadTotalTimeoutConstant    uint32
	WriteTotalTimeoutMultiplier uint32
	WriteTotalTimeoutConstant   uint32
}

var (
	kernel32               = syscall.NewLazyDLL("kernel32.dll")
	procGetCommState       = kernel32.NewProc("GetCommState")
	procSetCommState       = kernel32.NewProc("SetCommState")
	procSetCommTimeouts    = kernel32.NewProc("SetCommTimeouts")
	procEscapeCommFunction = kernel32.NewProc("EscapeCommFunction")
	comNamePattern         = regexp.MustCompile(`(?i)^COM([0-9]+)$`)
)

type windowsSerialPort struct {
	file provisionReadWriteCloser
}

func (port *windowsSerialPort) Read(buffer []byte) (int, error) {
	count, err := port.file.Read(buffer)
	// With the configured COMMTIMEOUTS, ReadFile succeeds with zero bytes when
	// no serial data arrives during the 100 ms poll. os.File exposes that case
	// as io.EOF, but it is a timeout rather than a disconnected device.
	if count == 0 && errors.Is(err, io.EOF) {
		return 0, nil
	}
	return count, err
}

func (port *windowsSerialPort) Write(buffer []byte) (int, error) {
	return port.file.Write(buffer)
}

func (port *windowsSerialPort) Close() error {
	return port.file.Close()
}

func windowsCallSucceeded(result uintptr, callErr error) error {
	if result != 0 {
		return nil
	}
	if callErr != nil && !errors.Is(callErr, syscall.Errno(0)) {
		return callErr
	}
	return syscall.EINVAL
}

func listSerialPortNames() ([]string, error) {
	command := exec.Command("reg.exe", "query", `HKLM\HARDWARE\DEVICEMAP\SERIALCOMM`)
	command.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	output, err := command.Output()
	if err != nil {
		return nil, fmt.Errorf("COM 포트 목록 조회 실패: %w", err)
	}
	seen := make(map[string]bool)
	var ports []string
	for _, line := range strings.Split(string(output), "\n") {
		fields := strings.Fields(line)
		if len(fields) == 0 {
			continue
		}
		name := strings.ToUpper(fields[len(fields)-1])
		if !comNamePattern.MatchString(name) || seen[name] {
			continue
		}
		seen[name] = true
		ports = append(ports, name)
	}
	sort.Slice(ports, func(i, j int) bool {
		left, _ := strconv.Atoi(comNamePattern.FindStringSubmatch(ports[i])[1])
		right, _ := strconv.Atoi(comNamePattern.FindStringSubmatch(ports[j])[1])
		return left < right
	})
	return ports, nil
}

func openSerialPort(name string) (provisionReadWriteCloser, error) {
	if !comNamePattern.MatchString(strings.ToUpper(strings.TrimSpace(name))) {
		return nil, errors.New("올바른 COM 포트 이름이 아닙니다")
	}
	path, err := syscall.UTF16PtrFromString(`\\.\` + strings.ToUpper(strings.TrimSpace(name)))
	if err != nil {
		return nil, err
	}
	handle, err := syscall.CreateFile(
		path, syscall.GENERIC_READ|syscall.GENERIC_WRITE, 0, nil,
		syscall.OPEN_EXISTING, 0, 0,
	)
	if err != nil {
		return nil, err
	}
	closeOnError := true
	defer func() {
		if closeOnError {
			_ = syscall.CloseHandle(handle)
		}
	}()

	dcb := windowsDCB{Length: uint32(unsafe.Sizeof(windowsDCB{}))}
	result, _, callErr := procGetCommState.Call(uintptr(handle), uintptr(unsafe.Pointer(&dcb)))
	if err := windowsCallSucceeded(result, callErr); err != nil {
		return nil, err
	}
	dcb.BaudRate = serialBaudRate
	dcb.ByteSize = 8
	dcb.Parity = 0
	dcb.StopBits = 0
	dcb.Flags |= 1
	dcb.Flags &^= (3 << 4) | (1 << 8) | (1 << 9) | (3 << 12)
	result, _, callErr = procSetCommState.Call(uintptr(handle), uintptr(unsafe.Pointer(&dcb)))
	if err := windowsCallSucceeded(result, callErr); err != nil {
		return nil, err
	}
	timeouts := windowsCommTimeouts{
		ReadIntervalTimeout:       ^uint32(0),
		ReadTotalTimeoutConstant:  100,
		WriteTotalTimeoutConstant: 1000,
	}
	result, _, callErr = procSetCommTimeouts.Call(uintptr(handle), uintptr(unsafe.Pointer(&timeouts)))
	if err := windowsCallSucceeded(result, callErr); err != nil {
		return nil, err
	}
	// CH343P DTR/RTS are wired to reset/download. Keep both deasserted and do
	// not pulse them. If opening the handle still caused one reset, HELLO
	// discovery waits for the normal firmware boot instead of reopening it.
	_, _, _ = procEscapeCommFunction.Call(uintptr(handle), clrDTR)
	_, _, _ = procEscapeCommFunction.Call(uintptr(handle), clrRTS)

	file := os.NewFile(uintptr(handle), strings.ToUpper(strings.TrimSpace(name)))
	if file == nil {
		return nil, errors.New("COM handle을 Go 파일로 변환하지 못했습니다")
	}
	closeOnError = false
	return &windowsSerialPort{file: file}, nil
}
