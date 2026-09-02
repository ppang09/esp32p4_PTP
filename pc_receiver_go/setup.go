package main

import (
	"context"
	"errors"
	"fmt"
	"strings"
	"time"
)

type SetupStage string

const (
	SetupStageSavingWiFi      SetupStage = "saving_wifi"
	SetupStageConnectingWiFi  SetupStage = "connecting_wifi"
	SetupStageSelectingRoute  SetupStage = "selecting_pc_route"
	SetupStageStartingServer  SetupStage = "starting_receiver"
	SetupStageSavingReceiver  SetupStage = "saving_receiver"
	SetupStageTestingReceiver SetupStage = "testing_receiver"
	SetupStageReadingRemote   SetupStage = "reading_remote"
	SetupStageCompleting      SetupStage = "completing"
)

type SetupProgress struct {
	Stage   SetupStage
	Message string
}

type SetupInput struct {
	SSID       string
	Password   string
	Output     string
	ManualPCIP string
}

type SetupResult struct {
	P4IPv4          string
	PCIPv4          string
	RemoteAvailable bool
}

type p4SetupDevice interface {
	HelloInfo() P4Hello
	SetWiFi(context.Context, string, string) error
	ApplyWiFi(context.Context) (string, error)
	SetReceiver(context.Context, string, int, string) error
	SetAuthToken(context.Context, string) error
	TestReceiver(context.Context) error
	RemoteInfo(context.Context) (P4RemoteInfo, error)
	MarkComplete(context.Context) error
}

func (device *P4ProvisionDevice) HelloInfo() P4Hello {
	return device.Hello
}

func reportSetup(progress func(SetupProgress), stage SetupStage, message string) {
	if progress != nil {
		progress(SetupProgress{Stage: stage, Message: message})
	}
}

func (app *ReceiverApp) waitServerListening(ctx context.Context) error {
	ticker := time.NewTicker(50 * time.Millisecond)
	defer ticker.Stop()
	for {
		app.mu.Lock()
		status := app.serverStatus
		running := app.serverRunning
		lastError := app.serverLastError
		app.mu.Unlock()
		if status == "Listening" && running {
			return nil
		}
		if !running && status == "Stopped" {
			if lastError != "" {
				return fmt.Errorf("Receiver TCP 시작 실패: %s", lastError)
			}
			return errors.New("Receiver TCP 서버가 시작되지 않았습니다")
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ticker.C:
		}
	}
}

func (app *ReceiverApp) completeFirstRunSetup(
	ctx context.Context,
	device p4SetupDevice,
	input SetupInput,
	progress func(SetupProgress),
) (SetupResult, error) {
	if device == nil || strings.TrimSpace(input.SSID) == "" ||
		strings.TrimSpace(input.Output) == "" {
		return SetupResult{}, errors.New("Wi-Fi와 저장 폴더를 선택하세요")
	}
	hello := device.HelloInfo()
	if hello.DeviceID == "" {
		return SetupResult{}, errors.New("P4 HELLO 정보가 없습니다")
	}

	reportSetup(progress, SetupStageSavingWiFi, "P4 NVS에 Wi-Fi 설정 저장")
	if err := device.SetWiFi(ctx, input.SSID, input.Password); err != nil {
		return SetupResult{}, fmt.Errorf("Wi-Fi 설정 저장 실패: %w", err)
	}
	reportSetup(progress, SetupStageConnectingWiFi, "Wi-Fi 연결 및 DHCP 확인")
	p4IPv4, err := device.ApplyWiFi(ctx)
	if err != nil {
		return SetupResult{}, fmt.Errorf("Wi-Fi 연결 실패: %w", err)
	}

	reportSetup(progress, SetupStageSelectingRoute, "P4 경로의 PC IPv4 자동 선택")
	pcIPv4 := strings.TrimSpace(input.ManualPCIP)
	if pcIPv4 == "" {
		pcIPv4, err = selectRouteLocalIPv4(p4IPv4)
		if err != nil {
			return SetupResult{}, fmt.Errorf("PC IPv4 자동 선택 실패: %w", err)
		}
	}

	cfg := app.configSnapshot()
	applyConfigDefaults(&cfg, app.appDir)
	if strings.TrimSpace(cfg.Token) == "" || cfg.Token == "change-me" {
		cfg.Token, err = generateTetherToken()
		if err != nil {
			return SetupResult{}, fmt.Errorf("인증 token 생성 실패: %w", err)
		}
	}
	port, err := parsePort(cfg.Port, "TCP 포트")
	if err != nil {
		return SetupResult{}, err
	}
	cfg.ConfigVersion = currentConfigVersion
	cfg.ConfigPresent = true
	cfg.LegacyConfig = false
	cfg.ProvisioningComplete = false
	cfg.Bind = "0.0.0.0"
	cfg.Output = strings.TrimSpace(input.Output)
	cfg.P4DeviceID = hello.DeviceID
	cfg.P4SSID = input.SSID
	cfg.ManualPCIPv4 = strings.TrimSpace(input.ManualPCIP)
	cfg.P4Remote.Host = p4IPv4

	app.stopServerAndWait(5 * time.Second)
	if err := app.updateConfig(cfg); err != nil {
		return SetupResult{}, err
	}
	reportSetup(progress, SetupStageStartingServer, "Receiver TCP 서버 시작")
	if err := app.startServer(); err != nil {
		return SetupResult{}, err
	}
	listenContext, cancelListen := context.WithTimeout(ctx, 5*time.Second)
	err = app.waitServerListening(listenContext)
	cancelListen()
	if err != nil {
		return SetupResult{}, err
	}

	reportSetup(progress, SetupStageSavingReceiver, "P4 NVS에 Receiver endpoint와 인증 저장")
	if err := device.SetReceiver(ctx, pcIPv4, port, hello.DeviceID); err != nil {
		return SetupResult{}, fmt.Errorf("Receiver endpoint 저장 실패: %w", err)
	}
	if err := device.SetAuthToken(ctx, cfg.Token); err != nil {
		return SetupResult{}, fmt.Errorf("Receiver 인증 저장 실패: %w", err)
	}

	reportSetup(progress, SetupStageTestingReceiver, "P4 → Receiver TCP 인증 검사")
	if err := device.TestReceiver(ctx); err != nil {
		return SetupResult{}, fmt.Errorf("Receiver 연결 검사 실패: %s", describeProvisionError(err))
	}

	remoteAvailable := false
	reportSetup(progress, SetupStageReadingRemote, "선택적 S3 Remote 설정 확인")
	if remote, remoteErr := device.RemoteInfo(ctx); remoteErr == nil &&
		remote.Enabled && remote.KeyAvailable {
		remoteAvailable = true
		cfg.P4Remote.Port = TextValue(fmt.Sprintf("%d", remote.Port))
		cfg.P4Remote.Key = remote.Key
		if remote.SenderID != 0 {
			cfg.S3Sender.SenderID = TextValue(fmt.Sprintf("0x%08x", remote.SenderID))
		}
	}

	reportSetup(progress, SetupStageCompleting, "필수 연결 검증 완료 상태 저장")
	if err := device.MarkComplete(ctx); err != nil {
		return SetupResult{}, fmt.Errorf("P4 setup 완료 저장 실패: %w", err)
	}
	cfg.ProvisioningComplete = true
	if err := app.updateConfig(cfg); err != nil {
		return SetupResult{}, err
	}
	return SetupResult{
		P4IPv4: p4IPv4, PCIPv4: pcIPv4, RemoteAvailable: remoteAvailable,
	}, nil
}
