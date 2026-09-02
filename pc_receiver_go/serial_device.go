package main

import (
	"context"
	"errors"
	"fmt"
	"strings"
	"time"
)

func probeP4Port(ctx context.Context, portName string) (*P4ProvisionDevice, error) {
	transport, err := openSerialPort(portName)
	if err != nil {
		return nil, err
	}
	client := newProvisionClient(transport)
	device := &P4ProvisionDevice{PortName: portName, client: client}
	bootGrace := time.NewTimer(350 * time.Millisecond)
	select {
	case <-ctx.Done():
		bootGrace.Stop()
		_ = device.Close()
		return nil, ctx.Err()
	case <-bootGrace.C:
	}

	var lastHelloErr error
	for {
		requestContext, cancel := context.WithTimeout(ctx, 800*time.Millisecond)
		hello, helloErr := requestP4Hello(requestContext, client)
		cancel()
		if helloErr == nil {
			device.Hello = hello
			return device, nil
		}
		lastHelloErr = helloErr
		select {
		case <-ctx.Done():
			_ = device.Close()
			return nil, fmt.Errorf("포트는 열렸지만 P4 HELLO 응답이 없습니다 (마지막 오류: %v)", lastHelloErr)
		case <-time.After(250 * time.Millisecond):
		}
	}
}

func findP4Device(ctx context.Context, manualPort string) (*P4ProvisionDevice, []string, error) {
	ports, err := listSerialPortNames()
	if err != nil {
		return nil, nil, err
	}
	if manualPort != "" {
		device, probeErr := probeP4Port(ctx, manualPort)
		return device, ports, probeErr
	}
	if len(ports) == 0 {
		return nil, ports, errors.New("연결된 COM 포트가 없습니다")
	}

	probeContext, cancel := context.WithCancel(ctx)
	defer cancel()
	type result struct {
		port   string
		device *P4ProvisionDevice
		err    error
	}
	results := make(chan result, len(ports))
	for _, port := range ports {
		port := port
		go func() {
			device, probeErr := probeP4Port(probeContext, port)
			if probeErr == nil && device != nil {
				select {
				case results <- result{port: port, device: device}:
				case <-probeContext.Done():
					_ = device.Close()
				}
				return
			}
			// The channel is sized for every probe, so an error can always be
			// reported even when the parent timeout fired at the same instant.
			results <- result{port: port, err: probeErr}
		}()
	}
	diagnostics := make([]string, 0, len(ports))
	for len(diagnostics) < len(ports) {
		found := <-results
		if found.err == nil && found.device != nil {
			cancel()
			return found.device, ports, nil
		}
		diagnostics = append(diagnostics, fmt.Sprintf("%s: %v", found.port, found.err))
	}
	return nil, ports, fmt.Errorf("P4를 찾지 못했습니다 (%s)", strings.Join(diagnostics, "; "))
}
