package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestLoadPythonCompatibleConfig(t *testing.T) {
	directory := t.TempDir()
	path := filepath.Join(directory, "receiver_config.json")
	data := []byte(`{
  "bind": "127.0.0.1",
  "port": 5001,
  "output": "C:\\Photos",
  "token": "secret",
  "p4_remote": {"host":"192.0.2.10","port":"5002","key":"integration-test-secret"},
  "s3_sender": {"sender_id":"0x23","repeat":3,"timeout":2.0,"config_port":5003}
}`)
	if err := os.WriteFile(path, data, 0o600); err != nil {
		t.Fatal(err)
	}
	cfg, err := loadConfig(path, directory)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.Port != "5001" || cfg.P4Remote.Port != "5002" ||
		cfg.S3Sender.Repeat != "3" || cfg.S3Sender.Timeout != "2.0" {
		t.Fatalf("numeric compatibility failed: %+v", cfg)
	}
	if err := saveConfig(path, cfg); err != nil {
		t.Fatal(err)
	}
	if _, err := loadConfig(path, directory); err != nil {
		t.Fatalf("saved config could not be reloaded: %v", err)
	}
}

func TestConfigMigrationDistinguishesFreshCompleteAndLegacy(t *testing.T) {
	directory := t.TempDir()

	fresh, err := loadConfig(filepath.Join(directory, "missing.json"), directory)
	if err != nil {
		t.Fatal(err)
	}
	if !fresh.NeedsSetup() || fresh.LegacyConfig {
		t.Fatalf("fresh config classification = %+v", fresh)
	}

	completePath := filepath.Join(directory, "complete.json")
	completeJSON := []byte(`{
  "config_version": 2,
  "provisioning_complete": true,
  "bind": "0.0.0.0",
  "port": "5001",
  "output": "C:\\Photos",
  "token": "0123456789abcdef0123456789abcdef"
}`)
	if err := os.WriteFile(completePath, completeJSON, 0o600); err != nil {
		t.Fatal(err)
	}
	complete, err := loadConfig(completePath, directory)
	if err != nil {
		t.Fatal(err)
	}
	if complete.NeedsSetup() || complete.LegacyConfig {
		t.Fatalf("complete config classification = %+v", complete)
	}

	legacyPath := filepath.Join(directory, "legacy.json")
	legacyJSON := []byte(`{
  "bind": "0.0.0.0",
  "port": 5001,
  "output": "C:\\Photos",
  "token": "legacy-valid-token"
}`)
	if err := os.WriteFile(legacyPath, legacyJSON, 0o600); err != nil {
		t.Fatal(err)
	}
	legacy, err := loadConfig(legacyPath, directory)
	if err != nil {
		t.Fatal(err)
	}
	if legacy.NeedsSetup() || !legacy.LegacyConfig {
		t.Fatalf("legacy config classification = %+v", legacy)
	}
}

func TestJournalPersistsDuplicateKeys(t *testing.T) {
	path := filepath.Join(t.TempDir(), "history.jsonl")
	journal, err := openJournal(path)
	if err != nil {
		t.Fatal(err)
	}
	entry := JournalEntry{DeviceID: "camera", TransferID: "0000000000000042", Filename: "a.jpg"}
	if err := journal.Add(entry); err != nil {
		t.Fatal(err)
	}
	reopened, err := openJournal(path)
	if err != nil {
		t.Fatal(err)
	}
	if !reopened.Has(entry.DeviceID, entry.TransferID) {
		t.Fatal("journal entry did not survive reopen")
	}
}

func TestFTPModeConfigDefaultsAndValidation(t *testing.T) {
	directory := t.TempDir()
	cfg := defaultConfig(directory)
	if cfg.ReceiveMode != receiveModeTCP {
		t.Fatalf("default receive mode = %q", cfg.ReceiveMode)
	}
	if cfg.FTP.Port != "2121" || cfg.FTP.PassivePort != "50020" || cfg.FTP.Username != "canon" {
		t.Fatalf("default FTP config = %+v", cfg.FTP)
	}

	cfg.ReceiveMode = receiveModeFTP
	cfg.FTP.Password = "camera-secret"
	cfg.Token = ""
	port, err := validateServerConfig(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if port != 2121 {
		t.Fatalf("validated FTP port = %d", port)
	}
}

func TestConfiguredFTPModeDoesNotRequireP4Provisioning(t *testing.T) {
	cfg := defaultConfig(t.TempDir())
	cfg.ConfigPresent = true
	cfg.ReceiveMode = receiveModeFTP
	cfg.FTP.Password = "camera-secret"
	cfg.ProvisioningComplete = false
	if cfg.NeedsSetup() {
		t.Fatal("FTP mode incorrectly requires ESP32-P4 provisioning")
	}
}
