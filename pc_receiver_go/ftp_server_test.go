package main

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
	"time"
)

func TestFTPServerStoresAuthenticatedPassiveUpload(t *testing.T) {
	output := t.TempDir()
	reports := make(chan string, 16)
	saved := make(chan string, 1)
	server := &FTPServer{
		Bind:        "127.0.0.1",
		Port:        0,
		PassivePort: 0,
		Output:      output,
		Username:    "canon",
		Password:    "camera-secret",
		Report:      func(message string) { reports <- message },
		Saved:       func(path string) { saved <- path },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- server.Run(ctx) }()

	address := waitFTPListeningAddress(t, reports)
	conn, err := net.DialTimeout("tcp4", address, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "TYPE I")
	expectFTPReply(t, reader, 200)
	sendFTPCommand(t, conn, "PASV")
	pasv := expectFTPReply(t, reader, 227)
	dataAddress := parsePASVAddress(t, pasv)
	dataConn, err := net.DialTimeout("tcp4", dataAddress, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	sendFTPCommand(t, conn, "STOR A/DCIM/100EOS5D/IMG_0001.JPG")
	expectFTPReply(t, reader, 150)
	want := []byte("canon-ftp-image")
	if _, err := dataConn.Write(want); err != nil {
		t.Fatal(err)
	}
	if err := dataConn.Close(); err != nil {
		t.Fatal(err)
	}
	expectFTPReply(t, reader, 226)

	select {
	case path := <-saved:
		if filepath.Base(path) != "IMG_0001.JPG" {
			t.Fatalf("saved path = %q", path)
		}
	case <-time.After(time.Second):
		t.Fatal("Saved callback was not called")
	}
	got, err := os.ReadFile(filepath.Join(output, "A", "DCIM", "100EOS5D", "IMG_0001.JPG"))
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != string(want) {
		t.Fatalf("stored contents = %q, want %q", got, want)
	}

	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("Run returned %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("FTP server did not stop")
	}
}

func TestFTPServerRejectsParentDirectoryUpload(t *testing.T) {
	output := t.TempDir()
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:     "127.0.0.1",
		Port:     0,
		Output:   output,
		Username: "canon",
		Password: "camera-secret",
		Report:   func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "STOR ../../escape.JPG")
	expectFTPReply(t, reader, 550)

	if _, err := os.Stat(filepath.Join(filepath.Dir(output), "escape.JPG")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("path traversal created an outside file: %v", err)
	}
	if _, err := os.Stat(filepath.Join(output, "escape.JPG")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("path traversal was silently rewritten inside root: %v", err)
	}
}

func TestFTPServerStoresActiveModeUpload(t *testing.T) {
	output := t.TempDir()
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:     "127.0.0.1",
		Port:     0,
		Output:   output,
		Username: "canon",
		Password: "camera-secret",
		Report:   func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)

	dataListener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer dataListener.Close()
	dataPort := dataListener.Addr().(*net.TCPAddr).Port
	sendFTPCommand(t, conn, fmt.Sprintf("PORT 127,0,0,1,%d,%d", dataPort/256, dataPort%256))
	expectFTPReply(t, reader, 200)
	sendFTPCommand(t, conn, "STOR IMG_0002.CR2")
	expectFTPReply(t, reader, 150)
	dataConn, err := dataListener.Accept()
	if err != nil {
		t.Fatal(err)
	}
	want := []byte("canon-active-raw")
	if _, err := dataConn.Write(want); err != nil {
		t.Fatal(err)
	}
	if err := dataConn.Close(); err != nil {
		t.Fatal(err)
	}
	expectFTPReply(t, reader, 226)

	got, err := os.ReadFile(filepath.Join(output, "IMG_0002.CR2"))
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != string(want) {
		t.Fatalf("stored contents = %q, want %q", got, want)
	}
}

func TestFTPServerSupportsCanonFolderNavigation(t *testing.T) {
	output := t.TempDir()
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:     "127.0.0.1",
		Port:     0,
		Output:   output,
		Username: "canon",
		Password: "camera-secret",
		Report:   func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "PWD")
	if reply := expectFTPReply(t, reader, 257); !strings.Contains(reply, `"/"`) {
		t.Fatalf("root PWD reply = %q", reply)
	}
	sendFTPCommand(t, conn, "MKD A")
	expectFTPReply(t, reader, 257)
	sendFTPCommand(t, conn, "CWD A")
	expectFTPReply(t, reader, 250)
	sendFTPCommand(t, conn, "MKD DCIM")
	expectFTPReply(t, reader, 257)
	sendFTPCommand(t, conn, "CWD DCIM")
	expectFTPReply(t, reader, 250)
	sendFTPCommand(t, conn, "PWD")
	if reply := expectFTPReply(t, reader, 257); !strings.Contains(reply, `"/A/DCIM"`) {
		t.Fatalf("nested PWD reply = %q", reply)
	}
	sendFTPCommand(t, conn, "CDUP")
	expectFTPReply(t, reader, 250)
	if _, err := os.Stat(filepath.Join(output, "A", "DCIM")); err != nil {
		t.Fatalf("camera folder tree was not created: %v", err)
	}
}

func TestFTPServerListsTargetFoldersOverPassiveDataConnection(t *testing.T) {
	output := t.TempDir()
	if err := os.Mkdir(filepath.Join(output, "A"), 0o755); err != nil {
		t.Fatal(err)
	}
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:        "127.0.0.1",
		Port:        0,
		PassivePort: 0,
		Output:      output,
		Username:    "canon",
		Password:    "camera-secret",
		Report:      func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "PASV")
	dataAddress := parsePASVAddress(t, expectFTPReply(t, reader, 227))
	dataConn, err := net.DialTimeout("tcp4", dataAddress, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	sendFTPCommand(t, conn, "NLST")
	expectFTPReply(t, reader, 150)
	listing, err := io.ReadAll(dataConn)
	if err != nil {
		t.Fatal(err)
	}
	if err := dataConn.Close(); err != nil {
		t.Fatal(err)
	}
	expectFTPReply(t, reader, 226)
	if !strings.Contains(string(listing), "A") {
		t.Fatalf("NLST listing = %q", listing)
	}
}

func TestFTPServerSupportsCommonCanonSessionCommands(t *testing.T) {
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:     "127.0.0.1",
		Port:     0,
		Output:   t.TempDir(),
		Username: "canon",
		Password: "camera-secret",
		Report:   func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "SYST")
	expectFTPReply(t, reader, 215)
	for _, command := range []string{"OPTS UTF8 ON", "MODE S", "STRU F", "ALLO 1048576", "CLNT Canon EOS"} {
		sendFTPCommand(t, conn, command)
		expectFTPReply(t, reader, 200)
	}
	sendFTPCommand(t, conn, "FEAT")
	features := readFTPFeatureReply(t, reader)
	if !strings.Contains(features, "UTF8") || !strings.Contains(features, "SIZE") {
		t.Fatalf("FEAT reply = %q", features)
	}
}

func TestFTPServerReportsFileMetadata(t *testing.T) {
	output := t.TempDir()
	if err := os.WriteFile(filepath.Join(output, "IMG_0042.JPG"), []byte("1234567"), 0o600); err != nil {
		t.Fatal(err)
	}
	reports := make(chan string, 16)
	server := &FTPServer{
		Bind:     "127.0.0.1",
		Port:     0,
		Output:   output,
		Username: "canon",
		Password: "camera-secret",
		Report:   func(message string) { reports <- message },
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go func() { _ = server.Run(ctx) }()

	conn, err := net.DialTimeout("tcp4", waitFTPListeningAddress(t, reports), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	reader := bufio.NewReader(conn)
	expectFTPReply(t, reader, 220)
	sendFTPCommand(t, conn, "USER canon")
	expectFTPReply(t, reader, 331)
	sendFTPCommand(t, conn, "PASS camera-secret")
	expectFTPReply(t, reader, 230)
	sendFTPCommand(t, conn, "SIZE IMG_0042.JPG")
	if reply := expectFTPReply(t, reader, 213); reply != "213 7" {
		t.Fatalf("SIZE reply = %q", reply)
	}
	sendFTPCommand(t, conn, "MDTM IMG_0042.JPG")
	if reply := expectFTPReply(t, reader, 213); !regexp.MustCompile(`^213 \d{14}$`).MatchString(reply) {
		t.Fatalf("MDTM reply = %q", reply)
	}
}

func waitFTPListeningAddress(t *testing.T, reports <-chan string) string {
	t.Helper()
	select {
	case message := <-reports:
		if !strings.HasPrefix(message, "LISTENING ") {
			t.Fatalf("first report = %q", message)
		}
		return strings.TrimPrefix(message, "LISTENING ")
	case <-time.After(time.Second):
		t.Fatal("FTP server did not start")
		return ""
	}
}

func sendFTPCommand(t *testing.T, conn net.Conn, command string) {
	t.Helper()
	if _, err := fmt.Fprintf(conn, "%s\r\n", command); err != nil {
		t.Fatal(err)
	}
}

func expectFTPReply(t *testing.T, reader *bufio.Reader, code int) string {
	t.Helper()
	line, err := reader.ReadString('\n')
	if err != nil {
		t.Fatal(err)
	}
	line = strings.TrimRight(line, "\r\n")
	if !strings.HasPrefix(line, strconv.Itoa(code)+" ") {
		t.Fatalf("FTP reply = %q, want code %d", line, code)
	}
	return line
}

func parsePASVAddress(t *testing.T, reply string) string {
	t.Helper()
	match := regexp.MustCompile(`\((\d+),(\d+),(\d+),(\d+),(\d+),(\d+)\)`).FindStringSubmatch(reply)
	if match == nil {
		t.Fatalf("invalid PASV reply %q", reply)
	}
	values := make([]int, 6)
	for index := range values {
		values[index], _ = strconv.Atoi(match[index+1])
	}
	return net.JoinHostPort(
		fmt.Sprintf("%d.%d.%d.%d", values[0], values[1], values[2], values[3]),
		strconv.Itoa(values[4]*256+values[5]),
	)
}

func readFTPFeatureReply(t *testing.T, reader *bufio.Reader) string {
	t.Helper()
	var lines []string
	for {
		line, err := reader.ReadString('\n')
		if err != nil {
			t.Fatal(err)
		}
		line = strings.TrimRight(line, "\r\n")
		lines = append(lines, line)
		if line == "211 End" {
			return strings.Join(lines, "\n")
		}
		if len(lines) > 20 {
			t.Fatalf("unterminated FEAT reply: %q", lines)
		}
	}
}
