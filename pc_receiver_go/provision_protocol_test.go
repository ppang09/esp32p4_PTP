package main

import (
	"bytes"
	"testing"
)

func TestProvisionDecoderResynchronizesAfterLogsAndCorruptFrame(t *testing.T) {
	corrupt, err := encodeProvisionFrame(provisionFrame{
		Type:      provisionTypeHelloResponse,
		RequestID: 7,
		Payload:   []byte("corrupt"),
	})
	if err != nil {
		t.Fatal(err)
	}
	corrupt[len(corrupt)-1] ^= 0xff

	want := provisionFrame{
		Type:      provisionTypeStatusResponse,
		RequestID: 42,
		Payload:   []byte{0, 0, 4, 'r', 'e', 'a', 'd', 'y'},
	}
	valid, err := encodeProvisionFrame(want)
	if err != nil {
		t.Fatal(err)
	}

	decoder := newProvisionDecoder()
	stream := append([]byte("I (123) CANON_PTP: boot log\r\n"), corrupt...)
	stream = append(stream, []byte("more console output\r\n")...)
	stream = append(stream, valid...)

	var got []provisionFrame
	for offset := 0; offset < len(stream); {
		end := offset + 7
		if end > len(stream) {
			end = len(stream)
		}
		got = append(got, decoder.Push(stream[offset:end])...)
		offset = end
	}

	if len(got) != 1 {
		t.Fatalf("decoded %d frames, want 1", len(got))
	}
	if got[0].Type != want.Type || got[0].RequestID != want.RequestID ||
		!bytes.Equal(got[0].Payload, want.Payload) {
		t.Fatalf("decoded frame = %+v, want %+v", got[0], want)
	}
}
