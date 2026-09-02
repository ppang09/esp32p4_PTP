package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"hash/crc32"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"
)

func helloPayload(deviceID, token string) []byte {
	payload := make([]byte, 2+len(deviceID)+2+len(token))
	binary.BigEndian.PutUint16(payload[:2], uint16(len(deviceID)))
	copy(payload[2:], deviceID)
	position := 2 + len(deviceID)
	binary.BigEndian.PutUint16(payload[position:position+2], uint16(len(token)))
	copy(payload[position+2:], token)
	return payload
}

func fileBeginPayload(transferID uint64, name string, content []byte, crc uint32) []byte {
	payload := make([]byte, 22+len(name))
	binary.BigEndian.PutUint64(payload[0:8], transferID)
	binary.BigEndian.PutUint64(payload[8:16], uint64(len(content)))
	binary.BigEndian.PutUint32(payload[16:20], crc)
	binary.BigEndian.PutUint16(payload[20:22], uint16(len(name)))
	copy(payload[22:], name)
	return payload
}

func TestReceiveFileEndToEnd(t *testing.T) {
	directory := t.TempDir()
	journal, err := openJournal(filepath.Join(directory, "history.jsonl"))
	if err != nil {
		t.Fatal(err)
	}
	saved := make(chan string, 1)
	server := &ReceiverServer{
		Output: filepath.Join(directory, "received"), Token: "secret-token",
		Journal: journal, Saved: func(path string) { saved <- path },
	}
	serverSide, clientSide := net.Pipe()
	done := make(chan error, 1)
	go func() {
		_, err := server.handleConnection(serverSide)
		done <- err
	}()

	if err := writeFrame(clientSide, frameHello, helloPayload("camera", "secret-token")); err != nil {
		t.Fatal(err)
	}
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameHelloOK {
		t.Fatalf("HELLO response: frame=%+v err=%v", frame, err)
	}
	content := []byte("\xff\xd8verified jpeg payload\xff\xd9")
	begin := fileBeginPayload(7, "capture.jpg", content, crc32.ChecksumIEEE(content))
	if err := writeFrame(clientSide, frameFileBegin, begin); err != nil {
		t.Fatal(err)
	}
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameReady {
		t.Fatalf("FILE_BEGIN response: frame=%+v err=%v", frame, err)
	}
	if err := writeFrame(clientSide, frameFileData, content); err != nil {
		t.Fatal(err)
	}
	if err := writeFrame(clientSide, frameFileEnd, nil); err != nil {
		t.Fatal(err)
	}
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameACKOK {
		t.Fatalf("FILE_END response: frame=%+v err=%v", frame, err)
	}
	_ = clientSide.Close()
	if err := <-done; err != nil {
		t.Fatal(err)
	}

	path := <-saved
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(data, content) {
		t.Fatalf("saved content differs: %x", data)
	}
	if !journal.Has("camera", "0000000000000007") {
		t.Fatal("transfer was not recorded in journal")
	}
	if _, err := os.Stat(filepath.Join(directory, "received", "capture.jpg.part")); !os.IsNotExist(err) {
		t.Fatal("partial file was not removed")
	}
}

func TestReceiveFileAcrossMultipleDataFrames(t *testing.T) {
	directory := t.TempDir()
	journal, _ := openJournal(filepath.Join(directory, "history.jsonl"))
	server := &ReceiverServer{Output: directory, Journal: journal}
	serverSide, clientSide := net.Pipe()
	content := bytes.Repeat([]byte("Canon-P4-stream-"), 96*1024)
	begin := fileBeginPayload(8, "multi-frame.jpg", content, crc32.ChecksumIEEE(content))
	result := make(chan error, 1)
	go func() {
		_, _, err := server.handleFile(serverSide, "camera", begin)
		result <- err
	}()
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameReady {
		t.Fatalf("READY response: frame=%+v err=%v", frame, err)
	}
	const chunkSize = 192 * 1024
	for offset := 0; offset < len(content); offset += chunkSize {
		end := min(offset+chunkSize, len(content))
		if err := writeFrame(clientSide, frameFileData, content[offset:end]); err != nil {
			t.Fatal(err)
		}
	}
	if err := writeFrame(clientSide, frameFileEnd, nil); err != nil {
		t.Fatal(err)
	}
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameACKOK {
		t.Fatalf("FILE_END response: frame=%+v err=%v", frame, err)
	}
	if err := <-result; err != nil {
		t.Fatal(err)
	}
	saved, err := os.ReadFile(filepath.Join(directory, "multi-frame.jpg"))
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(saved, content) {
		t.Fatal("multi-frame content differs")
	}
}

func TestReceiverServerListensOnTCP(t *testing.T) {
	probe, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	port := probe.Addr().(*net.TCPAddr).Port
	_ = probe.Close()

	directory := t.TempDir()
	journal, _ := openJournal(filepath.Join(directory, "history.jsonl"))
	reports := make(chan string, 20)
	server := &ReceiverServer{
		Bind: "127.0.0.1", Port: port, Output: directory, Token: "secret-token",
		Journal: journal, Report: func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- server.Run(ctx) }()
	select {
	case message := <-reports:
		if len(message) < len("LISTENING ") || message[:len("LISTENING ")] != "LISTENING " {
			t.Fatalf("unexpected first report: %s", message)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("server did not start")
	}

	conn, err := net.DialTimeout("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(port)), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
	_ = writeFrame(conn, frameHello, helloPayload("camera", "secret-token"))
	if frame, err := readFrame(conn); err != nil || frame.Kind != frameHelloOK {
		t.Fatalf("HELLO response: frame=%+v err=%v", frame, err)
	}
	_ = conn.Close()
	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("server did not stop")
	}
}

func TestBadCRCRequestsRetryAndRemovesPartialFile(t *testing.T) {
	directory := t.TempDir()
	journal, _ := openJournal(filepath.Join(directory, "history.jsonl"))
	server := &ReceiverServer{Output: directory, Journal: journal}
	serverSide, clientSide := net.Pipe()
	content := []byte("corrupted")
	begin := fileBeginPayload(9, "bad.jpg", content, crc32.ChecksumIEEE(content)+1)
	result := make(chan string, 1)
	go func() {
		message, _, _ := server.handleFile(serverSide, "camera", begin)
		result <- message
	}()
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameReady {
		t.Fatalf("READY response: frame=%+v err=%v", frame, err)
	}
	_ = writeFrame(clientSide, frameFileData, content)
	_ = writeFrame(clientSide, frameFileEnd, nil)
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameACKRetry {
		t.Fatalf("retry response: frame=%+v err=%v", frame, err)
	}
	if message := <-result; message != "CRC/size check failed; requested retry" {
		t.Fatalf("unexpected result: %s", message)
	}
	if _, err := os.Stat(filepath.Join(directory, "bad.jpg.part")); !os.IsNotExist(err) {
		t.Fatal("partial file was not removed")
	}
	if journal.Has("camera", "0000000000000009") {
		t.Fatal("failed transfer was recorded")
	}
}

func TestDuplicateTransferIsSkipped(t *testing.T) {
	directory := t.TempDir()
	journal, _ := openJournal(filepath.Join(directory, "history.jsonl"))
	if err := journal.Add(JournalEntry{DeviceID: "camera", TransferID: "000000000000000a"}); err != nil {
		t.Fatal(err)
	}
	server := &ReceiverServer{Output: directory, Journal: journal}
	serverSide, clientSide := net.Pipe()
	begin := fileBeginPayload(10, "again.jpg", nil, 0)
	result := make(chan string, 1)
	go func() {
		message, _, _ := server.handleFile(serverSide, "camera", begin)
		result <- message
	}()
	if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameSkip {
		t.Fatalf("SKIP response: frame=%+v err=%v", frame, err)
	}
	if message := <-result; message != "SKIP again.jpg (camera)" {
		t.Fatalf("unexpected result: %s", message)
	}
}

func TestAuthenticationFailure(t *testing.T) {
	directory := t.TempDir()
	journal, _ := openJournal(filepath.Join(directory, "history.jsonl"))
	server := &ReceiverServer{Output: directory, Token: "correct", Journal: journal}
	serverSide, clientSide := net.Pipe()
	result := make(chan bool, 1)
	go func() {
		authenticated, _ := server.handleConnection(serverSide)
		result <- authenticated
	}()
	_ = writeFrame(clientSide, frameHello, helloPayload("camera", "wrong"))
	frame, err := readFrame(clientSide)
	if err != nil || frame.Kind != frameAuthFail {
		t.Fatalf("AUTH response: frame=%+v err=%v", frame, err)
	}
	if <-result {
		t.Fatal("invalid token was accepted")
	}
}

func TestFilenameTraversalIsRemoved(t *testing.T) {
	name, err := sanitizeFilename(`..\folder/../../capture.CR2`)
	if err != nil {
		t.Fatal(err)
	}
	if name != "capture.CR2" {
		t.Fatalf("unexpected sanitized name: %q", name)
	}
	if !isRawImage(name) || isPreviewImage(name) {
		t.Fatal("RAW classification differs from Python receiver")
	}
}

func TestFrameRejectsOversizedPayload(t *testing.T) {
	var header [12]byte
	binary.BigEndian.PutUint32(header[0:4], frameMagic)
	binary.BigEndian.PutUint16(header[4:6], frameVersion)
	binary.BigEndian.PutUint16(header[6:8], frameFileData)
	binary.BigEndian.PutUint32(header[8:12], maxFramePayload+1)
	if _, err := readFrame(bytes.NewReader(header[:])); err == nil {
		t.Fatal("oversized frame was accepted")
	}
}

func TestFindLatestImageIgnoresPartialAndRAWFiles(t *testing.T) {
	directory := t.TempDir()
	older := filepath.Join(directory, "older.jpg")
	if err := os.WriteFile(older, []byte("jpeg"), 0o600); err != nil {
		t.Fatal(err)
	}
	time.Sleep(10 * time.Millisecond)
	_ = os.WriteFile(filepath.Join(directory, "newer.jpg.part"), []byte("partial"), 0o600)
	_ = os.WriteFile(filepath.Join(directory, "newer.cr2"), []byte("raw"), 0o600)
	if latest := findLatestImage(directory); latest != older {
		t.Fatalf("unexpected latest image: %s", latest)
	}
}

func BenchmarkReceiveEightMiB(b *testing.B) {
	directory := b.TempDir()
	journal, err := openJournal(filepath.Join(directory, "history.jsonl"))
	if err != nil {
		b.Fatal(err)
	}
	server := &ReceiverServer{Output: directory, Journal: journal}
	content := bytes.Repeat([]byte{0x5a}, 8*1024*1024)
	checksum := crc32.ChecksumIEEE(content)
	const chunkSize = 2 * 1024 * 1024
	b.SetBytes(int64(len(content)))
	b.ReportAllocs()
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		transferID := uint64(iteration + 1000)
		begin := fileBeginPayload(transferID, "benchmark.raw", content, checksum)
		serverSide, clientSide := net.Pipe()
		result := make(chan string, 1)
		go func() {
			_, path, err := server.handleFile(serverSide, "benchmark-camera", begin)
			if err != nil {
				b.Error(err)
			}
			result <- path
		}()
		if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameReady {
			b.Fatalf("READY response: frame=%+v err=%v", frame, err)
		}
		for offset := 0; offset < len(content); offset += chunkSize {
			if err := writeFrame(clientSide, frameFileData, content[offset:offset+chunkSize]); err != nil {
				b.Fatal(err)
			}
		}
		if err := writeFrame(clientSide, frameFileEnd, nil); err != nil {
			b.Fatal(err)
		}
		if frame, err := readFrame(clientSide); err != nil || frame.Kind != frameACKOK {
			b.Fatalf("ACK response: frame=%+v err=%v", frame, err)
		}
		path := <-result
		_ = clientSide.Close()
		_ = serverSide.Close()
		if err := os.Remove(path); err != nil {
			b.Fatal(err)
		}
	}
}
