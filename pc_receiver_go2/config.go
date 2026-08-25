package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// TextValue accepts both JSON strings and numbers. The Python receiver writes a
// mixture of both, so this keeps receiver_config.json compatible in both
// directions.
type TextValue string

func (v *TextValue) UnmarshalJSON(data []byte) error {
	var text string
	if err := json.Unmarshal(data, &text); err == nil {
		*v = TextValue(text)
		return nil
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.UseNumber()
	var number json.Number
	if err := decoder.Decode(&number); err != nil {
		return errors.New("value must be a string or number")
	}
	*v = TextValue(number.String())
	return nil
}

type RemoteConfig struct {
	Host string    `json:"host"`
	Port TextValue `json:"port"`
	Key  string    `json:"key"`
}

type SenderConfig struct {
	SenderID   TextValue `json:"sender_id"`
	Repeat     TextValue `json:"repeat"`
	Timeout    TextValue `json:"timeout"`
	ConfigPort TextValue `json:"config_port"`
}

type Config struct {
	Bind       string       `json:"bind"`
	Port       TextValue    `json:"port"`
	Output     string       `json:"output"`
	Token      string       `json:"token"`
	P4Remote   RemoteConfig `json:"p4_remote"`
	S3Sender   SenderConfig `json:"s3_sender"`
	BrowserURL string       `json:"-"`
}

func defaultConfig(appDir string) Config {
	return Config{
		Bind:   "0.0.0.0",
		Port:   "5001",
		Output: filepath.Join(appDir, "received"),
		P4Remote: RemoteConfig{
			Port: "5002",
		},
		S3Sender: SenderConfig{
			SenderID:   "0x00000001",
			Repeat:     "1",
			Timeout:    "1.5",
			ConfigPort: "5003",
		},
	}
}

func loadConfig(path, appDir string) (Config, error) {
	cfg := defaultConfig(appDir)
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return cfg, nil
	}
	if err != nil {
		return cfg, err
	}
	if err := json.Unmarshal(data, &cfg); err != nil {
		return defaultConfig(appDir), fmt.Errorf("설정 파일 읽기 실패: %w", err)
	}
	applyConfigDefaults(&cfg, appDir)
	return cfg, nil
}

func applyConfigDefaults(cfg *Config, appDir string) {
	if strings.TrimSpace(cfg.Bind) == "" {
		cfg.Bind = "0.0.0.0"
	}
	if cfg.Port == "" {
		cfg.Port = "5001"
	}
	if strings.TrimSpace(cfg.Output) == "" {
		cfg.Output = filepath.Join(appDir, "received")
	}
	if cfg.P4Remote.Port == "" {
		cfg.P4Remote.Port = "5002"
	}
	if cfg.S3Sender.SenderID == "" {
		cfg.S3Sender.SenderID = "0x00000001"
	}
	if cfg.S3Sender.Repeat == "" {
		cfg.S3Sender.Repeat = "1"
	}
	if cfg.S3Sender.Timeout == "" {
		cfg.S3Sender.Timeout = "1.5"
	}
	if cfg.S3Sender.ConfigPort == "" {
		cfg.S3Sender.ConfigPort = "5003"
	}
}

func saveConfig(path string, cfg Config) error {
	data, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	data = append(data, '\n')
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, 0o600); err != nil {
		return err
	}
	if err := replaceFile(tmp, path); err != nil {
		return err
	}
	return nil
}

func replaceFile(source, destination string) error {
	backup := destination + ".bak"
	_ = os.Remove(backup)
	if err := os.Rename(destination, backup); err != nil && !errors.Is(err, os.ErrNotExist) {
		_ = os.Remove(source)
		return err
	}
	if err := os.Rename(source, destination); err != nil {
		_ = os.Rename(backup, destination)
		_ = os.Remove(source)
		return err
	}
	_ = os.Remove(backup)
	return nil
}

func parsePort(value TextValue, name string) (int, error) {
	port, err := strconv.Atoi(strings.TrimSpace(string(value)))
	if err != nil || port < 1 || port > 65535 {
		return 0, fmt.Errorf("%s는 1~65535 범위여야 합니다", name)
	}
	return port, nil
}

func validateServerConfig(cfg Config) (int, error) {
	if strings.TrimSpace(cfg.Token) == "" || cfg.Token == "change-me" {
		return 0, errors.New("기본값이 아닌 인증 토큰을 입력하세요")
	}
	port, err := parsePort(cfg.Port, "TCP 포트")
	if err != nil {
		return 0, err
	}
	if strings.TrimSpace(cfg.Bind) == "" {
		return 0, errors.New("바인드 주소를 입력하세요")
	}
	if strings.TrimSpace(cfg.Output) == "" {
		return 0, errors.New("수신 폴더를 입력하세요")
	}
	return port, nil
}
