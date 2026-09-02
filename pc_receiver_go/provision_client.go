package main

import (
	"context"
	"errors"
	"io"
	"sync"
	"sync/atomic"
)

type provisionReadWriteCloser interface {
	io.Reader
	io.Writer
	io.Closer
}

type provisionClient struct {
	transport provisionReadWriteCloser
	frames    chan provisionFrame
	errors    chan error
	requestID atomic.Uint32
	requestMu sync.Mutex
}

func newProvisionClient(transport provisionReadWriteCloser) *provisionClient {
	client := &provisionClient{
		transport: transport,
		frames:    make(chan provisionFrame, 16),
		errors:    make(chan error, 1),
	}
	go client.readLoop()
	return client
}

func (client *provisionClient) readLoop() {
	decoder := newProvisionDecoder()
	buffer := make([]byte, 256)
	for {
		count, err := client.transport.Read(buffer)
		if count > 0 {
			for _, frame := range decoder.Push(buffer[:count]) {
				select {
				case client.frames <- frame:
				default:
				}
			}
		}
		if err != nil {
			select {
			case client.errors <- err:
			default:
			}
			return
		}
	}
}

func writeProvisionBytes(writer io.Writer, data []byte) error {
	for len(data) > 0 {
		count, err := writer.Write(data)
		if err != nil {
			return err
		}
		if count <= 0 {
			return io.ErrShortWrite
		}
		data = data[count:]
	}
	return nil
}

func (client *provisionClient) Request(ctx context.Context, kind byte, payload []byte) (provisionResponse, error) {
	client.requestMu.Lock()
	defer client.requestMu.Unlock()

	requestID := client.requestID.Add(1)
	packet, err := encodeProvisionFrame(provisionFrame{
		Type: kind, RequestID: requestID, Payload: payload,
	})
	if err != nil {
		return provisionResponse{}, err
	}
	if err := writeProvisionBytes(client.transport, packet); err != nil {
		return provisionResponse{}, err
	}
	expectedType := kind | provisionResponseBit
	for {
		select {
		case <-ctx.Done():
			return provisionResponse{}, ctx.Err()
		case err := <-client.errors:
			if err == nil {
				err = io.EOF
			}
			return provisionResponse{}, err
		case frame := <-client.frames:
			if frame.Type != expectedType || frame.RequestID != requestID {
				continue
			}
			response, err := decodeProvisionResponse(frame.Payload)
			if err != nil {
				return provisionResponse{}, err
			}
			if response.Status != 0 {
				return response, &provisionRequestError{
					Status: response.Status, Message: response.Message,
				}
			}
			return response, nil
		}
	}
}

func (client *provisionClient) Close() error {
	if client.transport == nil {
		return nil
	}
	return client.transport.Close()
}

type provisionRequestError struct {
	Status  uint16
	Message string
}

func (failure *provisionRequestError) Error() string {
	if failure.Message != "" {
		return failure.Message
	}
	return "P4 provisioning request failed"
}

func isProvisionStatus(err error, status uint16) bool {
	var failure *provisionRequestError
	return errors.As(err, &failure) && failure.Status == status
}
