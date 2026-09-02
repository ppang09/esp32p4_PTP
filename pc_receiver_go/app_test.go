package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

func TestWebConfigUpdatePreservesHiddenSecrets(t *testing.T) {
	directory := t.TempDir()
	configPath := filepath.Join(directory, "receiver_config.json")
	cfg := defaultConfig(directory)
	cfg.Token = strings.Repeat("a", 64)
	cfg.P4Remote.Key = strings.Repeat("b", 64)
	cfg.FTP.Password = "existing-ftp-password"
	cfg.ConfigPresent = true
	if err := saveConfig(configPath, cfg); err != nil {
		t.Fatal(err)
	}
	app, err := newReceiverApp(directory, configPath, filepath.Join(directory, "receiver_history.jsonl"))
	if err != nil {
		t.Fatal(err)
	}
	body := []byte(`{"receive_mode":"ftp","bind":"127.0.0.1","port":"5001","ftp":{"port":"2121","passive_port":"50020","username":"studio"},"output":"` + filepath.ToSlash(directory) + `","p4_remote":{"host":"192.0.2.8","port":"5002"},"s3_sender":{"sender_id":"0x1","repeat":"1","timeout":"1","config_port":"5003"}}`)
	request := httptest.NewRequest(http.MethodPost, "http://127.0.0.1/api/config", bytes.NewReader(body))
	request.RemoteAddr = "127.0.0.1:43210"
	request.Host = "127.0.0.1"
	request.Header.Set("Content-Type", "application/json")
	response := httptest.NewRecorder()
	app.routes().ServeHTTP(response, request)
	if response.Code != http.StatusOK {
		t.Fatalf("config update returned %d: %s", response.Code, response.Body.String())
	}
	updated := app.configSnapshot()
	if updated.Token != cfg.Token || updated.P4Remote.Key != cfg.P4Remote.Key || updated.FTP.Password != cfg.FTP.Password {
		t.Fatal("web config update replaced a hidden authentication secret")
	}
	if updated.ReceiveMode != receiveModeFTP || updated.FTP.Username != "studio" {
		t.Fatalf("FTP config update was not applied: %+v", updated.FTP)
	}
	stateJSON, err := json.Marshal(app.snapshot())
	if err != nil {
		t.Fatal(err)
	}
	if bytes.Contains(stateJSON, []byte(cfg.FTP.Password)) {
		t.Fatal("FTP password leaked through the application snapshot")
	}
}

func TestReceiverAppStartsSelectedFTPServer(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	ftpPort := reserveTCPPort(t)
	passivePort := reserveTCPPort(t)
	for passivePort == ftpPort {
		passivePort = reserveTCPPort(t)
	}
	for passivePort == ftpPort {
		passivePort = reserveTCPPort(t)
	}
	cfg := app.configSnapshot()
	cfg.ReceiveMode = receiveModeFTP
	cfg.Bind = "127.0.0.1"
	cfg.Output = filepath.Join(directory, "received")
	cfg.FTP.Port = TextValue(strconv.Itoa(ftpPort))
	cfg.FTP.PassivePort = TextValue(strconv.Itoa(passivePort))
	cfg.FTP.Username = "canon"
	cfg.FTP.Password = "camera-secret"
	if err := app.updateConfig(cfg); err != nil {
		t.Fatal(err)
	}
	if err := app.startServer(); err != nil {
		t.Fatal(err)
	}
	defer app.stopServerAndWait(time.Second)
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	if err := app.waitServerListening(ctx); err != nil {
		t.Fatal(err)
	}

	conn, err := net.DialTimeout("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(ftpPort)), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	if err := conn.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatal(err)
	}
	expectFTPReply(t, bufio.NewReader(conn), 220)
}

func TestReceiverConfigChangeRestartsRunningServerInSelectedMode(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	tcpPort := reserveTCPPort(t)
	ftpPort := reserveTCPPort(t)
	passivePort := reserveTCPPort(t)
	for passivePort == ftpPort {
		passivePort = reserveTCPPort(t)
	}
	cfg := app.configSnapshot()
	cfg.ReceiveMode = receiveModeTCP
	cfg.Bind = "127.0.0.1"
	cfg.Port = TextValue(strconv.Itoa(tcpPort))
	cfg.Output = filepath.Join(directory, "received")
	cfg.Token = "tcp-camera-secret"
	cfg.FTP.Port = TextValue(strconv.Itoa(ftpPort))
	cfg.FTP.PassivePort = TextValue(strconv.Itoa(passivePort))
	cfg.FTP.Username = "canon"
	cfg.FTP.Password = "ftp-camera-secret"
	if err := app.updateConfig(cfg); err != nil {
		t.Fatal(err)
	}
	if err := app.startServer(); err != nil {
		t.Fatal(err)
	}
	defer app.stopServerAndWait(time.Second)
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	if err := app.waitServerListening(ctx); err != nil {
		cancel()
		t.Fatal(err)
	}
	cancel()

	updated := app.configSnapshot()
	updated.ReceiveMode = receiveModeFTP
	if err := app.updateConfigAndRestartServer(updated); err != nil {
		t.Fatal(err)
	}
	conn, err := net.DialTimeout("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(ftpPort)), time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	if err := conn.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatal(err)
	}
	expectFTPReply(t, bufio.NewReader(conn), 220)
}

func reserveTCPPort(t *testing.T) int {
	t.Helper()
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	port := listener.Addr().(*net.TCPAddr).Port
	if err := listener.Close(); err != nil {
		t.Fatal(err)
	}
	return port
}

func TestSnapshotEncodesEmptyLogsAsArray(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	data, err := json.Marshal(app.snapshot())
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(data), `"logs":[]`) {
		t.Fatalf("empty logs must be a JSON array: %s", data)
	}
}

func TestSnapshotNeverExposesAuthenticationSecrets(t *testing.T) {
	directory := t.TempDir()
	configPath := filepath.Join(directory, "receiver_config.json")
	cfg := defaultConfig(directory)
	cfg.Token = "receiver-secret-token"
	cfg.P4Remote.Key = "remote-secret-hmac"
	if err := saveConfig(configPath, cfg); err != nil {
		t.Fatal(err)
	}
	app, err := newReceiverApp(
		directory, configPath, filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	data, err := json.Marshal(app.snapshot())
	if err != nil {
		t.Fatal(err)
	}
	for _, secret := range []string{cfg.Token, cfg.P4Remote.Key} {
		if strings.Contains(string(data), secret) {
			t.Fatalf("snapshot exposed secret %q: %s", secret, data)
		}
	}
}

func TestWebAPIAllowsLoopbackAndRejectsRemoteClients(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	handler := app.routes()

	local := httptest.NewRequest(http.MethodGet, "http://127.0.0.1/api/state", nil)
	local.RemoteAddr = "127.0.0.1:43210"
	local.Host = "127.0.0.1"
	localResponse := httptest.NewRecorder()
	handler.ServeHTTP(localResponse, local)
	if localResponse.Code != http.StatusOK {
		t.Fatalf("loopback request returned %d", localResponse.Code)
	}

	remote := httptest.NewRequest(http.MethodGet, "http://127.0.0.1/api/state", nil)
	remote.RemoteAddr = "192.0.2.5:43210"
	remote.Host = "127.0.0.1"
	remoteResponse := httptest.NewRecorder()
	handler.ServeHTTP(remoteResponse, remote)
	if remoteResponse.Code != http.StatusForbidden {
		t.Fatalf("remote request returned %d", remoteResponse.Code)
	}
}

func TestClosingLastUIConnectionRequestsAppShutdown(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	app.uiDisconnectGrace = 25 * time.Millisecond
	server := httptest.NewServer(app.routes())
	defer server.Close()

	response, err := http.Get(server.URL + "/api/lifecycle")
	if err != nil {
		t.Fatal(err)
	}
	if response.StatusCode != http.StatusOK {
		t.Fatalf("lifecycle status = %d, want 200", response.StatusCode)
	}
	if err := response.Body.Close(); err != nil {
		t.Fatal(err)
	}

	select {
	case <-app.shutdownRequested:
	case <-time.After(time.Second):
		t.Fatal("app shutdown was not requested after the UI closed")
	}
}

func TestUIReconnectCancelsPendingShutdown(t *testing.T) {
	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	app.uiDisconnectGrace = 100 * time.Millisecond
	server := httptest.NewServer(app.routes())
	defer server.Close()

	first, err := http.Get(server.URL + "/api/lifecycle")
	if err != nil {
		t.Fatal(err)
	}
	_ = first.Body.Close()
	time.Sleep(25 * time.Millisecond)

	second, err := http.Get(server.URL + "/api/lifecycle")
	if err != nil {
		t.Fatal(err)
	}
	defer second.Body.Close()
	select {
	case <-app.shutdownRequested:
		t.Fatal("app shut down after the UI reconnected")
	case <-time.After(150 * time.Millisecond):
	}
}

func TestWebUIServiceStopsAfterLastUIConnectionCloses(t *testing.T) {
	probe, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	address := probe.Addr().String()
	_ = probe.Close()

	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	app.uiDisconnectGrace = 25 * time.Millisecond
	done := make(chan error, 1)
	go func() { done <- app.runWebUI(address, false) }()

	var response *http.Response
	for attempt := 0; attempt < 20; attempt++ {
		response, err = http.Get("http://" + address + "/api/lifecycle")
		if err == nil {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if err != nil {
		t.Fatal(err)
	}
	_ = response.Body.Close()

	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("web UI service kept running after the last UI connection closed")
	}
}
