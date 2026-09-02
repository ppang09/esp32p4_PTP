package main

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"net"
)

type P4Hello struct {
	ProvisioningComplete bool
	WiFiConfigured       bool
	ReceiverConfigured   bool
	DeviceID             string
	FirmwareVersion      string
	Board                string
}

type P4Status struct {
	ProvisioningComplete bool
	WiFiConfigured       bool
	WiFiConnected        bool
	ReceiverConfigured   bool
	DisconnectReason     byte
	IPv4                 string
	SSID                 string
}

type P4WiFiNetwork struct {
	SSID     string
	RSSI     int8
	AuthMode byte
	Channel  byte
}

type P4RemoteInfo struct {
	Enabled      bool
	Port         uint16
	SenderID     uint32
	KeyAvailable bool
	Key          string
}

type P4ProvisionDevice struct {
	PortName string
	Hello    P4Hello
	client   *provisionClient
}

func (device *P4ProvisionDevice) Close() error {
	if device == nil || device.client == nil {
		return nil
	}
	return device.client.Close()
}

type provisionCursor struct {
	data   []byte
	offset int
}

func (cursor *provisionCursor) byte() (byte, error) {
	if cursor.offset >= len(cursor.data) {
		return 0, errors.New("P4 response is truncated")
	}
	value := cursor.data[cursor.offset]
	cursor.offset++
	return value, nil
}

func (cursor *provisionCursor) uint16() (uint16, error) {
	if cursor.offset+2 > len(cursor.data) {
		return 0, errors.New("P4 response is truncated")
	}
	value := binary.BigEndian.Uint16(cursor.data[cursor.offset : cursor.offset+2])
	cursor.offset += 2
	return value, nil
}

func (cursor *provisionCursor) uint32() (uint32, error) {
	if cursor.offset+4 > len(cursor.data) {
		return 0, errors.New("P4 response is truncated")
	}
	value := binary.BigEndian.Uint32(cursor.data[cursor.offset : cursor.offset+4])
	cursor.offset += 4
	return value, nil
}

func (cursor *provisionCursor) string() (string, error) {
	length, err := cursor.byte()
	if err != nil {
		return "", err
	}
	if cursor.offset+int(length) > len(cursor.data) {
		return "", errors.New("P4 response string is truncated")
	}
	value := string(cursor.data[cursor.offset : cursor.offset+int(length)])
	cursor.offset += int(length)
	return value, nil
}

func appendProvisionString(payload []byte, value string, maximum int) ([]byte, error) {
	if len(value) > maximum || len(value) > 255 {
		return nil, errors.New("provisioning string exceeds limit")
	}
	payload = append(payload, byte(len(value)))
	payload = append(payload, value...)
	return payload, nil
}

func requestP4Hello(ctx context.Context, client *provisionClient) (P4Hello, error) {
	response, err := client.Request(ctx, provisionTypeHello, nil)
	if err != nil {
		return P4Hello{}, err
	}
	cursor := provisionCursor{data: response.Body}
	flags, err := cursor.byte()
	if err != nil {
		return P4Hello{}, err
	}
	deviceID, err := cursor.string()
	if err != nil {
		return P4Hello{}, err
	}
	firmware, err := cursor.string()
	if err != nil {
		return P4Hello{}, err
	}
	board, err := cursor.string()
	if err != nil || cursor.offset != len(cursor.data) {
		return P4Hello{}, errors.New("invalid P4 HELLO response")
	}
	if deviceID == "" || board != "Waveshare ESP32-P4-WIFI6" {
		return P4Hello{}, errors.New("serial device is not the supported P4 board")
	}
	return P4Hello{
		ProvisioningComplete: flags&1 != 0,
		WiFiConfigured:       flags&2 != 0,
		ReceiverConfigured:   flags&4 != 0,
		DeviceID:             deviceID,
		FirmwareVersion:      firmware,
		Board:                board,
	}, nil
}

func (device *P4ProvisionDevice) Status(ctx context.Context) (P4Status, error) {
	response, err := device.client.Request(ctx, provisionTypeGetStatus, nil)
	if err != nil {
		return P4Status{}, err
	}
	cursor := provisionCursor{data: response.Body}
	flags, err := cursor.byte()
	if err != nil {
		return P4Status{}, err
	}
	reason, err := cursor.byte()
	if err != nil {
		return P4Status{}, err
	}
	ipv4, err := cursor.string()
	if err != nil {
		return P4Status{}, err
	}
	ssid, err := cursor.string()
	if err != nil || cursor.offset != len(cursor.data) {
		return P4Status{}, errors.New("invalid P4 status response")
	}
	return P4Status{
		ProvisioningComplete: flags&1 != 0,
		WiFiConfigured:       flags&2 != 0,
		WiFiConnected:        flags&4 != 0,
		ReceiverConfigured:   flags&8 != 0,
		DisconnectReason:     reason,
		IPv4:                 ipv4,
		SSID:                 ssid,
	}, nil
}

func (device *P4ProvisionDevice) ScanWiFi(ctx context.Context) ([]P4WiFiNetwork, error) {
	response, err := device.client.Request(ctx, provisionTypeWiFiScan, nil)
	if err != nil {
		return nil, err
	}
	cursor := provisionCursor{data: response.Body}
	count, err := cursor.byte()
	if err != nil {
		return nil, err
	}
	result := make([]P4WiFiNetwork, 0, int(count))
	for index := 0; index < int(count); index++ {
		ssid, err := cursor.string()
		if err != nil {
			return nil, err
		}
		rssi, err := cursor.byte()
		if err != nil {
			return nil, err
		}
		auth, err := cursor.byte()
		if err != nil {
			return nil, err
		}
		channel, err := cursor.byte()
		if err != nil {
			return nil, err
		}
		result = append(result, P4WiFiNetwork{
			SSID: ssid, RSSI: int8(rssi), AuthMode: auth, Channel: channel,
		})
	}
	if cursor.offset != len(cursor.data) {
		return nil, errors.New("invalid Wi-Fi scan response")
	}
	return result, nil
}

func (device *P4ProvisionDevice) SetWiFi(ctx context.Context, ssid, password string) error {
	if ssid == "" || len(ssid) > 32 || len(password) > 64 {
		return errors.New("Wi-Fi SSID 또는 비밀번호 길이가 올바르지 않습니다")
	}
	payload := []byte{byte(len(ssid)), byte(len(password))}
	payload = append(payload, ssid...)
	payload = append(payload, password...)
	_, err := device.client.Request(ctx, provisionTypeSetWiFi, payload)
	for index := range payload[2+len(ssid):] {
		payload[2+len(ssid)+index] = 0
	}
	return err
}

func (device *P4ProvisionDevice) ApplyWiFi(ctx context.Context) (string, error) {
	response, err := device.client.Request(ctx, provisionTypeApplyWiFi, nil)
	if err != nil {
		return "", err
	}
	cursor := provisionCursor{data: response.Body}
	ipv4, err := cursor.string()
	if err != nil || cursor.offset != len(cursor.data) || !usableUnicastIPv4(net.ParseIP(ipv4)) {
		return "", errors.New("P4가 유효한 DHCP IPv4를 반환하지 않았습니다")
	}
	return ipv4, nil
}

func (device *P4ProvisionDevice) SetReceiver(ctx context.Context, ipv4 string, port int, deviceID string) error {
	if !usableUnicastIPv4(net.ParseIP(ipv4)) || port < 1 || port > 65535 ||
		deviceID == "" || len(deviceID) > 63 {
		return errors.New("Receiver endpoint가 올바르지 않습니다")
	}
	payload := []byte{byte(len(ipv4)), byte(len(deviceID)), 0, 0}
	binary.BigEndian.PutUint16(payload[2:4], uint16(port))
	payload = append(payload, ipv4...)
	payload = append(payload, deviceID...)
	_, err := device.client.Request(ctx, provisionTypeSetReceiver, payload)
	return err
}

func (device *P4ProvisionDevice) SetAuthToken(ctx context.Context, token string) error {
	if token == "" || token == "change-me" || len(token) > 64 {
		return errors.New("Receiver 인증 token이 올바르지 않습니다")
	}
	payload, err := appendProvisionString(nil, token, 64)
	if err != nil {
		return err
	}
	_, requestErr := device.client.Request(ctx, provisionTypeSetAuth, payload)
	for index := range payload {
		payload[index] = 0
	}
	return requestErr
}

func (device *P4ProvisionDevice) TestReceiver(ctx context.Context) error {
	_, err := device.client.Request(ctx, provisionTypeTestReceiver, nil)
	return err
}

func (device *P4ProvisionDevice) RemoteInfo(ctx context.Context) (P4RemoteInfo, error) {
	response, err := device.client.Request(ctx, provisionTypeGetRemoteInfo, nil)
	if err != nil && !isProvisionStatus(err, 14) {
		return P4RemoteInfo{}, err
	}
	cursor := provisionCursor{data: response.Body}
	enabled, parseErr := cursor.byte()
	if parseErr != nil {
		return P4RemoteInfo{}, parseErr
	}
	port, parseErr := cursor.uint16()
	if parseErr != nil {
		return P4RemoteInfo{}, parseErr
	}
	senderID, parseErr := cursor.uint32()
	if parseErr != nil {
		return P4RemoteInfo{}, parseErr
	}
	keyAvailable, parseErr := cursor.byte()
	if parseErr != nil {
		return P4RemoteInfo{}, parseErr
	}
	key, parseErr := cursor.string()
	if parseErr != nil || cursor.offset != len(cursor.data) {
		return P4RemoteInfo{}, errors.New("invalid P4 remote info response")
	}
	return P4RemoteInfo{
		Enabled: enabled != 0, Port: port, SenderID: senderID,
		KeyAvailable: keyAvailable != 0, Key: key,
	}, err
}

func (device *P4ProvisionDevice) MarkComplete(ctx context.Context) error {
	_, err := device.client.Request(ctx, provisionTypeSetComplete, []byte{1})
	return err
}

func (device *P4ProvisionDevice) Reset(ctx context.Context) error {
	_, err := device.client.Request(ctx, provisionTypeReset, nil)
	return err
}

func describeProvisionError(err error) string {
	var failure *provisionRequestError
	if errors.As(err, &failure) {
		return fmt.Sprintf("P4 설정 오류 %d: %s", failure.Status, failure.Message)
	}
	return err.Error()
}
