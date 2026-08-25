package main

import (
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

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
