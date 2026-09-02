package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"hash/crc32"
)

const (
	provisionProtocolVersion = 1
	provisionHeaderSize      = 16
	provisionCRCSize         = 4
	provisionMaxPayload      = 2048
	provisionResponseBit     = 0x80

	provisionTypeHello                = 0x01
	provisionTypeGetStatus            = 0x02
	provisionTypeWiFiScan             = 0x03
	provisionTypeSetWiFi              = 0x04
	provisionTypeApplyWiFi            = 0x05
	provisionTypeSetReceiver          = 0x06
	provisionTypeSetAuth              = 0x07
	provisionTypeTestReceiver         = 0x08
	provisionTypeGetRemoteInfo        = 0x09
	provisionTypeReset                = 0x0a
	provisionTypeSetComplete          = 0x0b
	provisionTypeHelloResponse        = 0x81
	provisionTypeStatusResponse       = 0x82
	provisionTypeWiFiScanResponse     = 0x83
	provisionTypeSetWiFiResponse      = 0x84
	provisionTypeApplyWiFiResponse    = 0x85
	provisionTypeSetReceiverResponse  = 0x86
	provisionTypeSetAuthResponse      = 0x87
	provisionTypeTestReceiverResponse = 0x88
	provisionTypeRemoteInfoResponse   = 0x89
	provisionTypeResetResponse        = 0x8a
	provisionTypeSetCompleteResponse  = 0x8b
)

var provisionMagic = [4]byte{'P', '4', 'P', 'V'}

type provisionFrame struct {
	Type      byte
	RequestID uint32
	Payload   []byte
}

type provisionResponse struct {
	Status  uint16
	Message string
	Body    []byte
}

func encodeProvisionResponse(status uint16, message string, body []byte) []byte {
	if len(message) > 255 {
		message = message[:255]
	}
	payload := make([]byte, 3+len(message)+len(body))
	binary.BigEndian.PutUint16(payload[:2], status)
	payload[2] = byte(len(message))
	copy(payload[3:], message)
	copy(payload[3+len(message):], body)
	return payload
}

func decodeProvisionResponse(payload []byte) (provisionResponse, error) {
	if len(payload) < 3 {
		return provisionResponse{}, errors.New("provisioning response is too short")
	}
	messageLength := int(payload[2])
	if 3+messageLength > len(payload) {
		return provisionResponse{}, errors.New("provisioning response message is truncated")
	}
	return provisionResponse{
		Status:  binary.BigEndian.Uint16(payload[:2]),
		Message: string(payload[3 : 3+messageLength]),
		Body:    append([]byte(nil), payload[3+messageLength:]...),
	}, nil
}

func encodeProvisionFrame(frame provisionFrame) ([]byte, error) {
	if len(frame.Payload) > provisionMaxPayload {
		return nil, errors.New("provisioning payload exceeds limit")
	}
	total := provisionHeaderSize + len(frame.Payload) + provisionCRCSize
	packet := make([]byte, total)
	copy(packet[:4], provisionMagic[:])
	packet[4] = provisionProtocolVersion
	packet[5] = frame.Type
	binary.BigEndian.PutUint32(packet[8:12], frame.RequestID)
	binary.BigEndian.PutUint32(packet[12:16], uint32(len(frame.Payload)))
	copy(packet[provisionHeaderSize:], frame.Payload)
	checksumOffset := provisionHeaderSize + len(frame.Payload)
	binary.BigEndian.PutUint32(packet[checksumOffset:], crc32.ChecksumIEEE(packet[:checksumOffset]))
	return packet, nil
}

type provisionDecoder struct {
	buffer []byte
}

func newProvisionDecoder() *provisionDecoder {
	return &provisionDecoder{buffer: make([]byte, 0, provisionMaxPayload+provisionHeaderSize+provisionCRCSize)}
}

func (decoder *provisionDecoder) Push(data []byte) []provisionFrame {
	if len(data) > 0 {
		decoder.buffer = append(decoder.buffer, data...)
	}
	frames := make([]provisionFrame, 0, 1)
	for {
		magicAt := bytes.Index(decoder.buffer, provisionMagic[:])
		if magicAt < 0 {
			if len(decoder.buffer) > len(provisionMagic)-1 {
				decoder.buffer = append(decoder.buffer[:0], decoder.buffer[len(decoder.buffer)-(len(provisionMagic)-1):]...)
			}
			return frames
		}
		if magicAt > 0 {
			decoder.buffer = decoder.buffer[magicAt:]
		}
		if len(decoder.buffer) < provisionHeaderSize {
			return frames
		}
		if decoder.buffer[4] != provisionProtocolVersion || decoder.buffer[6] != 0 || decoder.buffer[7] != 0 {
			decoder.buffer = decoder.buffer[1:]
			continue
		}
		payloadLength := binary.BigEndian.Uint32(decoder.buffer[12:16])
		if payloadLength > provisionMaxPayload {
			decoder.buffer = decoder.buffer[1:]
			continue
		}
		frameLength := provisionHeaderSize + int(payloadLength) + provisionCRCSize
		if len(decoder.buffer) < frameLength {
			return frames
		}
		checksumOffset := frameLength - provisionCRCSize
		gotCRC := binary.BigEndian.Uint32(decoder.buffer[checksumOffset:frameLength])
		wantCRC := crc32.ChecksumIEEE(decoder.buffer[:checksumOffset])
		if gotCRC != wantCRC {
			decoder.buffer = decoder.buffer[1:]
			continue
		}
		payload := append([]byte(nil), decoder.buffer[provisionHeaderSize:checksumOffset]...)
		frames = append(frames, provisionFrame{
			Type:      decoder.buffer[5],
			RequestID: binary.BigEndian.Uint32(decoder.buffer[8:12]),
			Payload:   payload,
		})
		decoder.buffer = decoder.buffer[frameLength:]
	}
}
