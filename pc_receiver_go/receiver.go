package main

import (
	"bufio"
	"context"
	"crypto/subtle"
	"encoding/binary"
	"errors"
	"fmt"
	"hash"
	"hash/crc32"
	"io"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	frameMagic      = 0x50345450
	frameVersion    = 1
	maxFramePayload = 16 * 1024 * 1024

	frameHello     = 1
	frameHelloOK   = 2
	frameFileBegin = 3
	frameReady     = 4
	frameSkip      = 5
	frameFileData  = 6
	frameFileEnd   = 7
	frameACKOK     = 8
	frameACKRetry  = 9
	frameAuthFail  = 10

	fileTransferBufferSize = 256 * 1024
	connectionReadBuffer   = 128 * 1024
	socketReceiveBuffer    = 1024 * 1024
	connectionIdleTimeout  = 30 * time.Second
)

var fileTransferBufferPool = sync.Pool{
	New: func() any {
		buffer := make([]byte, fileTransferBufferSize)
		return &buffer
	},
}

type FrameHeader struct {
	Kind   uint16
	Length uint32
}

type Frame struct {
	Kind    uint16
	Payload []byte
}

type ReceiverServer struct {
	Bind    string
	Port    int
	Output  string
	Token   string
	Journal *Journal
	Report  func(string)
	Saved   func(string)
}

func readFrameHeader(reader io.Reader) (FrameHeader, error) {
	var header [12]byte
	if _, err := io.ReadFull(reader, header[:]); err != nil {
		if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
			return FrameHeader{}, io.EOF
		}
		return FrameHeader{}, err
	}
	magic := binary.BigEndian.Uint32(header[0:4])
	version := binary.BigEndian.Uint16(header[4:6])
	kind := binary.BigEndian.Uint16(header[6:8])
	length := binary.BigEndian.Uint32(header[8:12])
	if magic != frameMagic || version != frameVersion || length > maxFramePayload {
		return FrameHeader{}, errors.New("invalid frame")
	}
	return FrameHeader{Kind: kind, Length: length}, nil
}

func readFrame(reader io.Reader) (Frame, error) {
	header, err := readFrameHeader(reader)
	if err != nil {
		return Frame{}, err
	}
	if header.Length == 0 {
		return Frame{Kind: header.Kind}, nil
	}
	payload := make([]byte, int(header.Length))
	if _, err := io.ReadFull(reader, payload); err != nil {
		return Frame{}, err
	}
	return Frame{Kind: header.Kind, Payload: payload}, nil
}

func writeAll(writer io.Writer, data []byte) error {
	for len(data) > 0 {
		written, err := writer.Write(data)
		if err != nil {
			return err
		}
		if written == 0 {
			return io.ErrShortWrite
		}
		data = data[written:]
	}
	return nil
}

func writeFrame(writer io.Writer, kind uint16, payload []byte) error {
	if len(payload) > maxFramePayload {
		return errors.New("frame payload too large")
	}
	var header [12]byte
	binary.BigEndian.PutUint32(header[0:4], frameMagic)
	binary.BigEndian.PutUint16(header[4:6], frameVersion)
	binary.BigEndian.PutUint16(header[6:8], kind)
	binary.BigEndian.PutUint32(header[8:12], uint32(len(payload)))
	if err := writeAll(writer, header[:]); err != nil {
		return err
	}
	if len(payload) > 0 {
		return writeAll(writer, payload)
	}
	return nil
}

type fileWriteError struct {
	err error
}

func (failure *fileWriteError) Error() string { return failure.err.Error() }
func (failure *fileWriteError) Unwrap() error { return failure.err }

func streamFileData(reader io.Reader, file io.Writer, digest hash.Hash32, length uint32, buffer []byte) error {
	remaining := int64(length)
	for remaining > 0 {
		readSize := int64(len(buffer))
		if remaining < readSize {
			readSize = remaining
		}
		chunk := buffer[:int(readSize)]
		if _, err := io.ReadFull(reader, chunk); err != nil {
			return err
		}
		written, err := file.Write(chunk)
		if err != nil {
			return &fileWriteError{err: err}
		}
		if written != len(chunk) {
			return &fileWriteError{err: io.ErrShortWrite}
		}
		_, _ = digest.Write(chunk)
		remaining -= int64(len(chunk))
	}
	return nil
}

func parseHello(payload []byte) (deviceID, token string, err error) {
	if len(payload) < 4 {
		return "", "", errors.New("invalid HELLO frame")
	}
	idLength := int(binary.BigEndian.Uint16(payload[0:2]))
	if idLength > len(payload)-2 {
		return "", "", errors.New("HELLO device id length exceeds payload")
	}
	tokenPosition := 2 + idLength
	if len(payload) < tokenPosition+2 {
		return "", "", errors.New("HELLO token length is missing")
	}
	tokenLength := int(binary.BigEndian.Uint16(payload[tokenPosition : tokenPosition+2]))
	if tokenLength > len(payload)-tokenPosition-2 || len(payload) != tokenPosition+2+tokenLength {
		return "", "", errors.New("HELLO token length exceeds payload")
	}
	deviceID = strings.ToValidUTF8(string(payload[2:tokenPosition]), "\uFFFD")
	token = strings.ToValidUTF8(string(payload[tokenPosition+2:]), "\uFFFD")
	return deviceID, token, nil
}

func secureTokenEqual(received, expected string) bool {
	return subtle.ConstantTimeCompare([]byte(received), []byte(expected)) == 1
}

func sanitizeFilename(value string) (string, error) {
	value = strings.ToValidUTF8(value, "\uFFFD")
	value = strings.ReplaceAll(value, "\\", "/")
	name := filepath.Base(value)
	if name == "" || name == "." || name == string(filepath.Separator) {
		return "", errors.New("empty filename")
	}
	if strings.ContainsAny(name, "\x00") {
		return "", errors.New("invalid filename")
	}
	return name, nil
}

func uniqueFinalPath(output, name, transferID string) string {
	initial := filepath.Join(output, name)
	if _, err := os.Stat(initial); errors.Is(err, os.ErrNotExist) {
		return initial
	}
	extension := filepath.Ext(name)
	stem := strings.TrimSuffix(name, extension)
	candidate := filepath.Join(output, stem+"_"+transferID+extension)
	if _, err := os.Stat(candidate); errors.Is(err, os.ErrNotExist) {
		return candidate
	}
	for index := 2; ; index++ {
		candidate = filepath.Join(output, fmt.Sprintf("%s_%s_%d%s", stem, transferID, index, extension))
		if _, err := os.Stat(candidate); errors.Is(err, os.ErrNotExist) {
			return candidate
		}
	}
}

func (server *ReceiverServer) handleFile(conn net.Conn, deviceID string, payload []byte) (string, string, error) {
	if len(payload) < 22 {
		return "", "", errors.New("invalid FILE_BEGIN frame")
	}
	transferID := binary.BigEndian.Uint64(payload[0:8])
	size := binary.BigEndian.Uint64(payload[8:16])
	expectedCRC := binary.BigEndian.Uint32(payload[16:20])
	nameLength := int(binary.BigEndian.Uint16(payload[20:22]))
	if len(payload) != 22+nameLength {
		return "", "", errors.New("FILE_BEGIN filename length does not match payload")
	}
	name, err := sanitizeFilename(string(payload[22:]))
	if err != nil {
		return "", "", err
	}
	transferKey := fmt.Sprintf("%016x", transferID)
	if server.Journal.Has(deviceID, transferKey) {
		if err := writeFrame(conn, frameSkip, nil); err != nil {
			return "", "", err
		}
		return fmt.Sprintf("SKIP %s (%s)", name, deviceID), "", nil
	}
	if err := writeFrame(conn, frameReady, nil); err != nil {
		return "", "", err
	}
	if err := os.MkdirAll(server.Output, 0o755); err != nil {
		_ = writeFrame(conn, frameACKRetry, nil)
		return "", "", fmt.Errorf("file write failed after ACK_RETRY: %w", err)
	}

	partPath := filepath.Join(server.Output, name+".part")
	part, err := os.Create(partPath)
	if err != nil {
		_ = writeFrame(conn, frameACKRetry, nil)
		return "", "", fmt.Errorf("file write failed after ACK_RETRY: %w", err)
	}
	keepPart := false
	defer func() {
		_ = part.Close()
		if !keepPart {
			_ = os.Remove(partPath)
		}
	}()

	started := time.Now()
	digest := crc32.NewIEEE()
	var received uint64
	var transferBuffer *[]byte
	if size > 0 {
		transferBuffer = fileTransferBufferPool.Get().(*[]byte)
		defer fileTransferBufferPool.Put(transferBuffer)
	}
	for received < size {
		header, err := readFrameHeader(conn)
		if err != nil {
			return "", "", err
		}
		if header.Kind != frameFileData || header.Length == 0 ||
			uint64(header.Length) > size-received {
			return "", "", errors.New("invalid file data")
		}
		if err := streamFileData(conn, part, digest, header.Length, *transferBuffer); err != nil {
			var writeFailure *fileWriteError
			if errors.As(err, &writeFailure) {
				_ = writeFrame(conn, frameACKRetry, nil)
				return "", "", fmt.Errorf("file write failed after ACK_RETRY: %w", writeFailure)
			}
			return "", "", err
		}
		received += uint64(header.Length)
	}
	end, err := readFrame(conn)
	if err != nil {
		return "", "", err
	}
	if end.Kind != frameFileEnd || received != size || digest.Sum32() != expectedCRC {
		_ = writeFrame(conn, frameACKRetry, nil)
		return "CRC/size check failed; requested retry", "", nil
	}
	if err := part.Sync(); err != nil {
		_ = writeFrame(conn, frameACKRetry, nil)
		return fmt.Sprintf("FILE_ERROR %s; requested retry: %v", name, err), "", nil
	}
	if err := part.Close(); err != nil {
		_ = writeFrame(conn, frameACKRetry, nil)
		return fmt.Sprintf("FILE_ERROR %s; requested retry: %v", name, err), "", nil
	}
	finalPath := uniqueFinalPath(server.Output, name, transferKey)
	if err := os.Rename(partPath, finalPath); err != nil {
		_ = writeFrame(conn, frameACKRetry, nil)
		return fmt.Sprintf("FILE_ERROR %s; requested retry: %v", name, err), "", nil
	}
	keepPart = true

	entry := JournalEntry{
		DeviceID:   deviceID,
		TransferID: transferKey,
		Filename:   filepath.Base(finalPath),
		FileSize:   size,
		CRC32:      expectedCRC,
		ReceivedAt: time.Now().Unix(),
	}
	if err := server.Journal.Add(entry); err != nil {
		_ = os.Remove(finalPath)
		_ = writeFrame(conn, frameACKRetry, nil)
		return fmt.Sprintf("JOURNAL_ERROR %s; requested retry: %v", name, err), "", nil
	}
	if err := writeFrame(conn, frameACKOK, nil); err != nil {
		return "", "", err
	}
	elapsed := time.Since(started)
	if elapsed < time.Millisecond {
		elapsed = time.Millisecond
	}
	rateKiB := float64(size) / elapsed.Seconds() / 1024
	message := fmt.Sprintf(
		"SAVED %s (%d bytes, crc=%08x, %.2fs, %.0f KiB/s)",
		filepath.Base(finalPath), size, expectedCRC, elapsed.Seconds(), rateKiB,
	)
	return message, finalPath, nil
}

func (server *ReceiverServer) handleConnection(conn net.Conn) (bool, error) {
	frame, err := readFrame(conn)
	if err != nil {
		return false, err
	}
	if frame.Kind != frameHello {
		return false, errors.New("invalid HELLO frame")
	}
	deviceID, token, err := parseHello(frame.Payload)
	if err != nil {
		return false, err
	}
	if !secureTokenEqual(token, server.Token) {
		if err := writeFrame(conn, frameAuthFail, nil); err != nil {
			return false, err
		}
		return false, nil
	}
	if err := writeFrame(conn, frameHelloOK, nil); err != nil {
		return false, err
	}
	for {
		frame, err := readFrame(conn)
		if errors.Is(err, io.EOF) {
			return true, nil
		}
		if err != nil {
			return true, err
		}
		if frame.Kind != frameFileBegin {
			return true, errors.New("expected FILE_BEGIN frame")
		}
		message, savedPath, err := server.handleFile(conn, deviceID, frame.Payload)
		if err != nil {
			return true, err
		}
		server.report(message)
		if savedPath != "" && server.Saved != nil {
			server.Saved(savedPath)
		}
	}
}

func (server *ReceiverServer) report(message string) {
	if server.Report != nil {
		server.Report(message)
	}
}

func (server *ReceiverServer) Run(ctx context.Context) error {
	address := net.JoinHostPort(server.Bind, strconv.Itoa(server.Port))
	listener, err := net.Listen("tcp4", address)
	if err != nil {
		server.report("SERVER_ERROR " + err.Error())
		server.report("STOPPED")
		return err
	}
	defer func() {
		_ = listener.Close()
		server.report("STOPPED")
	}()
	go func() {
		<-ctx.Done()
		_ = listener.Close()
	}()
	server.report("LISTENING " + address)

	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			server.report("ERROR " + err.Error())
			continue
		}
		server.report("CONNECTED " + conn.RemoteAddr().String())
		if tcp, ok := conn.(*net.TCPConn); ok {
			_ = tcp.SetReadBuffer(socketReceiveBuffer)
			_ = tcp.SetKeepAlive(true)
			_ = tcp.SetKeepAlivePeriod(connectionIdleTimeout)
		}
		receiverConn := newIdleTimeoutConn(conn, connectionIdleTimeout)
		receiverConn = &bufferedReadConn{
			Conn:   receiverConn,
			reader: bufio.NewReaderSize(receiverConn, connectionReadBuffer),
		}
		connectionDone := make(chan struct{})
		go func() {
			select {
			case <-ctx.Done():
				_ = conn.Close()
			case <-connectionDone:
			}
		}()
		authenticated, handleErr := server.handleConnection(receiverConn)
		close(connectionDone)
		_ = conn.Close()
		if handleErr != nil && ctx.Err() == nil {
			server.report("ERROR " + handleErr.Error())
		} else if !authenticated {
			server.report("AUTH_FAIL")
		}
	}
}

func isPreviewImage(path string) bool {
	switch strings.ToLower(filepath.Ext(path)) {
	case ".jpg", ".jpeg":
		return true
	default:
		return false
	}
}

func isRawImage(path string) bool {
	switch strings.ToLower(filepath.Ext(path)) {
	case ".cr2", ".cr3", ".crw":
		return true
	default:
		return false
	}
}

func findLatestImage(output string) string {
	entries, err := os.ReadDir(output)
	if err != nil {
		return ""
	}
	var latest string
	var latestTime time.Time
	for _, entry := range entries {
		if entry.IsDir() || !isPreviewImage(entry.Name()) {
			continue
		}
		info, err := entry.Info()
		if err == nil && (latest == "" || info.ModTime().After(latestTime)) {
			latest = filepath.Join(output, entry.Name())
			latestTime = info.ModTime()
		}
	}
	return latest
}
