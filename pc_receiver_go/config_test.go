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
