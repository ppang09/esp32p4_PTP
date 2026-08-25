package main

import (
	"bufio"
	"encoding/json"
	"fmt"
	"os"
	"sync"
	"time"
)

type JournalEntry struct {
	DeviceID   string `json:"device_id"`
	TransferID string `json:"transfer_id"`
	Filename   string `json:"filename"`
	FileSize   uint64 `json:"file_size"`
	CRC32      uint32 `json:"crc32"`
	ReceivedAt int64  `json:"received_at"`
}

// Journal is an append-only duplicate-transfer history. Keeping it JSONL
// avoids CGO and external database dependencies while preserving durable
// duplicate suppression across launches.
type Journal struct {
	mu      sync.Mutex
	path    string
	entries map[string]struct{}
}

func openJournal(path string) (*Journal, error) {
	j := &Journal{path: path, entries: make(map[string]struct{})}
	file, err := os.Open(path)
	if os.IsNotExist(err) {
		return j, nil
	}
	if err != nil {
		return nil, err
	}
	defer file.Close()

	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 64*1024), 1024*1024)
	line := 0
	for scanner.Scan() {
		line++
		var entry JournalEntry
		if err := json.Unmarshal(scanner.Bytes(), &entry); err != nil {
			return nil, fmt.Errorf("수신 이력 %d행 손상: %w", line, err)
		}
		j.entries[journalKey(entry.DeviceID, entry.TransferID)] = struct{}{}
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return j, nil
}

func journalKey(deviceID, transferID string) string {
	return deviceID + "\x00" + transferID
}

func (j *Journal) Has(deviceID, transferID string) bool {
	j.mu.Lock()
	defer j.mu.Unlock()
	_, ok := j.entries[journalKey(deviceID, transferID)]
	return ok
}

func (j *Journal) Add(entry JournalEntry) error {
	j.mu.Lock()
	defer j.mu.Unlock()
	key := journalKey(entry.DeviceID, entry.TransferID)
	if _, ok := j.entries[key]; ok {
		return nil
	}
	if entry.ReceivedAt == 0 {
		entry.ReceivedAt = time.Now().Unix()
	}
	file, err := os.OpenFile(j.path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return err
	}
	encoder := json.NewEncoder(file)
	if err := encoder.Encode(entry); err != nil {
		_ = file.Close()
		return err
	}
	if err := file.Sync(); err != nil {
		_ = file.Close()
		return err
	}
	if err := file.Close(); err != nil {
		return err
	}
	j.entries[key] = struct{}{}
	return nil
}
