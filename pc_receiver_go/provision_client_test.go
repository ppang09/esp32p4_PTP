package main

import (
	"context"
	"net"
	"testing"
	"time"
)

func TestProvisionClientMatchesResponseRequestIDAmidConsoleOutput(t *testing.T) {
	clientSide, deviceSide := net.Pipe()
	defer clientSide.Close()
	defer deviceSide.Close()

	go func() {
		decoder := newProvisionDecoder()
		buffer := make([]byte, 256)
		for {
			n, err := deviceSide.Read(buffer)
			if err != nil {
				return
			}
			frames := decoder.Push(buffer[:n])
			if len(frames) == 0 {
				continue
			}
			request := frames[0]
			_, _ = deviceSide.Write([]byte("I (99) boot: console line\r\n"))
			wrong, _ := encodeProvisionFrame(provisionFrame{
				Type: request.Type | provisionResponseBit, RequestID: request.RequestID + 1,
				Payload: encodeProvisionResponse(0, "wrong", nil),
			})
			_, _ = deviceSide.Write(wrong)
			correct, _ := encodeProvisionFrame(provisionFrame{
				Type: request.Type | provisionResponseBit, RequestID: request.RequestID,
				Payload: encodeProvisionResponse(0, "ok", []byte{0x42}),
			})
			_, _ = deviceSide.Write(correct)
			return
		}
	}()

	client := newProvisionClient(clientSide)
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	response, err := client.Request(ctx, provisionTypeGetStatus, nil)
	if err != nil {
		t.Fatal(err)
	}
	if response.Status != 0 || response.Message != "ok" ||
		len(response.Body) != 1 || response.Body[0] != 0x42 {
		t.Fatalf("unexpected response: %+v", response)
	}
}
