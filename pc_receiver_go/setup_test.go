package main

import (
	"context"
	"fmt"
	"net"
	"path/filepath"
	"testing"
)

type fakeSetupP4 struct {
	hello        P4Hello
	wifiSSID     string
	password     string
	receiverIP   string
	receiverPort int
	token        string
	completed    bool
}

func (fake *fakeSetupP4) HelloInfo() P4Hello { return fake.hello }
func (fake *fakeSetupP4) SetWiFi(_ context.Context, ssid, password string) error {
	fake.wifiSSID, fake.password = ssid, password
	return nil
}
func (fake *fakeSetupP4) ApplyWiFi(context.Context) (string, error) {
	return "192.168.70.42", nil
}
func (fake *fakeSetupP4) SetReceiver(_ context.Context, ip string, port int, _ string) error {
	fake.receiverIP, fake.receiverPort = ip, port
	return nil
}
func (fake *fakeSetupP4) SetAuthToken(_ context.Context, token string) error {
	fake.token = token
	return nil
}
func (*fakeSetupP4) TestReceiver(context.Context) error { return nil }
func (*fakeSetupP4) RemoteInfo(context.Context) (P4RemoteInfo, error) {
	return P4RemoteInfo{}, fmt.Errorf("optional remote unavailable")
}
func (fake *fakeSetupP4) MarkComplete(context.Context) error {
	fake.completed = true
	return nil
}

func TestFirstRunSetupPersistsOnlyAfterRequiredChecks(t *testing.T) {
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	port := listener.Addr().(*net.TCPAddr).Port
	_ = listener.Close()

	directory := t.TempDir()
	app, err := newReceiverApp(
		directory,
		filepath.Join(directory, "receiver_config.json"),
		filepath.Join(directory, "receiver_history.jsonl"),
	)
	if err != nil {
		t.Fatal(err)
	}
	cfg := app.configSnapshot()
	cfg.Port = TextValue(fmt.Sprintf("%d", port))
	if err := app.updateConfig(cfg); err != nil {
		t.Fatal(err)
	}
	fake := &fakeSetupP4{hello: P4Hello{DeviceID: "esp32p4-test"}}
	result, err := app.completeFirstRunSetup(context.Background(), fake, SetupInput{
		SSID: "Studio", Password: "wifi secret", Output: filepath.Join(directory, "photos"),
		ManualPCIP: "192.168.70.10",
	}, nil)
	defer app.stopServerAndWait(0)
	if err != nil {
		t.Fatal(err)
	}
	stored, err := loadConfig(app.configPath, directory)
	if err != nil {
		t.Fatal(err)
	}
	if !stored.ProvisioningComplete || stored.NeedsSetup() || !fake.completed {
		t.Fatalf("setup was not committed: config=%+v fake=%+v", stored, fake)
	}
	if fake.receiverIP != result.PCIPv4 || fake.receiverPort != port ||
		len(fake.token) != 64 || fake.wifiSSID != "Studio" || fake.password != "wifi secret" {
		t.Fatalf("unexpected negotiated values: result=%+v fake=%+v", result, fake)
	}
}
