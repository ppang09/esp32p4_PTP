package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"net"
	"testing"
	"time"
)

func decodeHex(t *testing.T, value string) []byte {
	t.Helper()
	data, err := hex.DecodeString(value)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func TestRemoteProtocolMatchesPythonVectors(t *testing.T) {
	const key = "integration-test-secret"
	command := encodeCommand(3, 0x42, 99, 1234567890, key)
	expectedCommand := decodeHex(t,
		"50345243010300000000004200000063499602d25a4ee0880331334ee419ccc5455c15ad")
	if !bytes.Equal(command, expectedCommand) {
		t.Fatalf("command differs:\n got %x\nwant %x", command, expectedCommand)
	}

	ackPacket := encodeACK(0, 3, 0x42, 99, key)
	expectedACK := decodeHex(t,
		"503452410100030000000042000000638694e5e2fc9bc01766b67bf15a48d598")
	if !bytes.Equal(ackPacket, expectedACK) {
		t.Fatalf("ACK differs:\n got %x\nwant %x", ackPacket, expectedACK)
	}
	ack, err := decodeACK(ackPacket, key)
	if err != nil {
		t.Fatal(err)
	}
	if ack.Result != 0 || ack.Command != 3 || ack.SenderID != 0x42 || ack.Sequence != 99 {
		t.Fatalf("unexpected ACK: %+v", ack)
	}

	config, err := encodeS3Config(net.ParseIP("192.168.70.42"), 5002, 1, 123, key)
	if err != nil {
		t.Fatal(err)
	}
	expectedConfig := decodeHex(t,
		"533343460101138a00000001c0a8462a0000007b282f38c71e2703f1007a0cf338e40766")
	if !bytes.Equal(config, expectedConfig) {
		t.Fatalf("S3 config differs:\n got %x\nwant %x", config, expectedConfig)
	}
	configACK := encodeS3ConfigACK(0, net.ParseIP("192.168.70.42"), 5002, 1, 123, key)
	expectedConfigACK := decodeHex(t,
		"533343410100138a00000001c0a8462a0000007b6f2874fc97b3d28a302bb57254ffd1dd")
	if !bytes.Equal(configACK, expectedConfigACK) {
		t.Fatalf("S3 ACK differs:\n got %x\nwant %x", configACK, expectedConfigACK)
	}
}

func TestRemoteCommandReceivesAuthenticatedACK(t *testing.T) {
	const key = "integration-test-secret"
	server, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer server.Close()
	errors := make(chan error, 1)
	go func() {
		buffer := make([]byte, 128)
		n, peer, err := server.ReadFromUDP(buffer)
		if err != nil {
			errors <- err
			return
		}
		packet := buffer[:n]
		senderID := binary.BigEndian.Uint32(packet[8:12])
		sequence := binary.BigEndian.Uint32(packet[12:16])
		_, err = server.WriteToUDP(encodeACK(0, packet[5], senderID, sequence, key), peer)
		errors <- err
	}()

	settings := RemoteSettings{
		Host: "127.0.0.1", Port: server.LocalAddr().(*net.UDPAddr).Port,
		Key: key, SenderID: 0x42, Repeat: 1, Timeout: time.Second,
	}
	results, err := sendRemoteCommand(settings, "shoot", 99)
	if err != nil {
		t.Fatal(err)
	}
	if err := <-errors; err != nil {
		t.Fatal(err)
	}
	if len(results) != 1 || results[0] == nil || results[0].Result != 0 ||
		results[0].SenderID != 0x42 || results[0].Sequence != 99 {
		t.Fatalf("unexpected results: %+v", results)
	}
}

func TestS3ProvisioningReceivesAuthenticatedACK(t *testing.T) {
	const key = "integration-test-secret"
	server, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer server.Close()
	errors := make(chan error, 1)
	go func() {
		buffer := make([]byte, 128)
		n, peer, err := server.ReadFromUDP(buffer)
		if err != nil {
			errors <- err
			return
		}
		packet := buffer[:n]
		targetPort := binary.BigEndian.Uint16(packet[6:8])
		senderID := binary.BigEndian.Uint32(packet[8:12])
		targetValue := binary.BigEndian.Uint32(packet[12:16])
		target := net.IPv4(byte(targetValue>>24), byte(targetValue>>16), byte(targetValue>>8), byte(targetValue))
		nonce := binary.BigEndian.Uint32(packet[16:20])
		_, err = server.WriteToUDP(encodeS3ConfigACK(0, target, targetPort, senderID, nonce, key), peer)
		errors <- err
	}()

	settings := RemoteSettings{
		Host: "192.168.70.42", Port: 5002, Key: key, SenderID: 1,
		Repeat: 1, Timeout: time.Second,
	}
	result, err := provisionS3Target(
		settings, server.LocalAddr().(*net.UDPAddr).Port, 1, net.IPv4(127, 0, 0, 1),
	)
	if err != nil {
		t.Fatal(err)
	}
	if err := <-errors; err != nil {
		t.Fatal(err)
	}
	if result.ACK.Result != 0 || result.ACK.SenderID != 1 ||
		!result.ACK.TargetIP.Equal(net.ParseIP("192.168.70.42")) {
		t.Fatalf("unexpected result: %+v", result)
	}
}

func TestS3DiscoveryPacketRoundTrip(t *testing.T) {
	const key = "integration-test-secret"
	request := encodeS3Discover(0x10203040, key)
	if len(request) != configSize || string(request[:4]) != "S3DQ" {
		t.Fatalf("unexpected discovery request: %x", request)
	}
	response := encodeS3DiscoverResponse(0x42, 0x10203040, key)
	result, err := decodeS3DiscoverResponse(response, key)
	if err != nil {
		t.Fatal(err)
	}
	if result.SenderID != 0x42 || result.Nonce != 0x10203040 {
		t.Fatalf("unexpected discovery result: %+v", result)
	}
	response[len(response)-1] ^= 0xff
	if _, err := decodeS3DiscoverResponse(response, key); err == nil {
		t.Fatal("tampered discovery response was accepted")
	}
}
