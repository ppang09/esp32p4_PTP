package main

import (
	"context"
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"mime"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

//go:embed web/*
var webFiles embed.FS

type LogItem struct {
	Time    string `json:"time"`
	Message string `json:"message"`
}

type RemoteConfigView struct {
	Host          string    `json:"host"`
	Port          TextValue `json:"port"`
	KeyConfigured bool      `json:"key_configured"`
}

type FTPConfigView struct {
	Port               TextValue `json:"port"`
	PassivePort        TextValue `json:"passive_port"`
	Username           string    `json:"username"`
	PasswordConfigured bool      `json:"password_configured"`
}

type ConfigView struct {
	ConfigVersion        int              `json:"config_version"`
	ProvisioningComplete bool             `json:"provisioning_complete"`
	ReceiveMode          string           `json:"receive_mode"`
	Bind                 string           `json:"bind"`
	Port                 TextValue        `json:"port"`
	FTP                  FTPConfigView    `json:"ftp"`
	Output               string           `json:"output"`
	P4DeviceID           string           `json:"p4_device_id,omitempty"`
	P4SSID               string           `json:"p4_ssid,omitempty"`
	P4Remote             RemoteConfigView `json:"p4_remote"`
	S3Sender             SenderConfig     `json:"s3_sender"`
	LegacyConfig         bool             `json:"legacy_config,omitempty"`
}

// ConfigUpdate keeps omitted fields, especially authentication secrets, unchanged.
// Pointer fields also retain compatibility with older local web clients that send
// a complete config document.
type ConfigUpdate struct {
	ReceiveMode  *string             `json:"receive_mode"`
	Bind         *string             `json:"bind"`
	Port         *TextValue          `json:"port"`
	FTP          *FTPConfigUpdate    `json:"ftp"`
	Output       *string             `json:"output"`
	Token        *string             `json:"token"`
	ManualPCIPv4 *string             `json:"manual_pc_ipv4"`
	P4Remote     *RemoteConfigUpdate `json:"p4_remote"`
	S3Sender     *SenderConfig       `json:"s3_sender"`
}

type FTPConfigUpdate struct {
	Port        *TextValue `json:"port"`
	PassivePort *TextValue `json:"passive_port"`
	Username    *string    `json:"username"`
	Password    *string    `json:"password"`
}

type RemoteConfigUpdate struct {
	Host *string    `json:"host"`
	Port *TextValue `json:"port"`
	Key  *string    `json:"key"`
}

func (update ConfigUpdate) apply(cfg Config) Config {
	if update.ReceiveMode != nil {
		cfg.ReceiveMode = *update.ReceiveMode
	}
	if update.Bind != nil {
		cfg.Bind = *update.Bind
	}
	if update.Port != nil {
		cfg.Port = *update.Port
	}
	if update.FTP != nil {
		if update.FTP.Port != nil {
			cfg.FTP.Port = *update.FTP.Port
		}
		if update.FTP.PassivePort != nil {
			cfg.FTP.PassivePort = *update.FTP.PassivePort
		}
		if update.FTP.Username != nil {
			cfg.FTP.Username = *update.FTP.Username
		}
		if update.FTP.Password != nil && *update.FTP.Password != "" {
			cfg.FTP.Password = *update.FTP.Password
		}
	}
	if update.Output != nil {
		cfg.Output = *update.Output
	}
	if update.Token != nil {
		cfg.Token = *update.Token
	}
	if update.ManualPCIPv4 != nil {
		cfg.ManualPCIPv4 = *update.ManualPCIPv4
	}
	if update.P4Remote != nil {
		if update.P4Remote.Host != nil {
			cfg.P4Remote.Host = *update.P4Remote.Host
		}
		if update.P4Remote.Port != nil {
			cfg.P4Remote.Port = *update.P4Remote.Port
		}
		if update.P4Remote.Key != nil {
			cfg.P4Remote.Key = *update.P4Remote.Key
		}
	}
	if update.S3Sender != nil {
		cfg.S3Sender = *update.S3Sender
	}
	return cfg
}

func configView(cfg Config) ConfigView {
	return ConfigView{
		ConfigVersion:        cfg.ConfigVersion,
		ProvisioningComplete: cfg.ProvisioningComplete,
		ReceiveMode:          cfg.ReceiveMode,
		Bind:                 cfg.Bind,
		Port:                 cfg.Port,
		FTP: FTPConfigView{
			Port: cfg.FTP.Port, PassivePort: cfg.FTP.PassivePort, Username: cfg.FTP.Username,
			PasswordConfigured: cfg.FTP.Password != "",
		},
		Output:     cfg.Output,
		P4DeviceID: cfg.P4DeviceID,
		P4SSID:     cfg.P4SSID,
		P4Remote: RemoteConfigView{
			Host: cfg.P4Remote.Host, Port: cfg.P4Remote.Port,
			KeyConfigured: cfg.P4Remote.Key != "",
		},
		S3Sender:     cfg.S3Sender,
		LegacyConfig: cfg.LegacyConfig,
	}
}

type AppSnapshot struct {
	Config         ConfigView `json:"config"`
	ServerRunning  bool       `json:"server_running"`
	ServerStatus   string     `json:"server_status"`
	RemoteBusy     bool       `json:"remote_busy"`
	RemoteStatus   string     `json:"remote_status"`
	PreviewURL     string     `json:"preview_url"`
	PreviewPath    string     `json:"-"`
	PreviewVersion int64      `json:"-"`
	PreviewCaption string     `json:"preview_caption"`
	Logs           []LogItem  `json:"logs"`
}

type ReceiverApp struct {
	mu              sync.Mutex
	configMu        sync.Mutex
	appDir          string
	configPath      string
	historyPath     string
	config          Config
	journal         *Journal
	serverCancel    context.CancelFunc
	serverDone      chan struct{}
	serverRunning   bool
	serverStatus    string
	serverLastError string
	remoteBusy      bool
	remoteStatus    string
	previewPath     string
	previewCaption  string
	previewVersion  int64
	logs            []LogItem

	uiClients           int
	uiDisconnectGrace   time.Duration
	uiShutdownTimer     *time.Timer
	shuttingDown        bool
	shutdownRequested   chan struct{}
	shutdownRequestOnce sync.Once
}

type receiveServer interface {
	Run(context.Context) error
}

func newReceiverApp(appDir, configPath, historyPath string) (*ReceiverApp, error) {
	cfg, configErr := loadConfig(configPath, appDir)
	journal, err := openJournal(historyPath)
	if err != nil {
		return nil, fmt.Errorf("수신 이력 열기 실패: %w", err)
	}
	app := &ReceiverApp{
		appDir:            appDir,
		configPath:        configPath,
		historyPath:       historyPath,
		config:            cfg,
		journal:           journal,
		serverStatus:      "Stopped",
		remoteStatus:      "Remote ready",
		previewCaption:    "이미지 수신 대기 중",
		uiDisconnectGrace: 2 * time.Second,
		shutdownRequested: make(chan struct{}),
	}
	if latest := findLatestImage(cfg.Output); latest != "" {
		app.previewPath = latest
		app.previewVersion = time.Now().UnixNano()
		app.previewCaption = filepath.Base(latest)
	}
	if configErr != nil {
		app.appendLogLocked(configErr.Error())
	}
	return app, nil
}

func (app *ReceiverApp) registerUIConnection() bool {
	app.mu.Lock()
	defer app.mu.Unlock()
	if app.shuttingDown {
		return false
	}
	app.uiClients++
	if app.uiShutdownTimer != nil {
		app.uiShutdownTimer.Stop()
		app.uiShutdownTimer = nil
	}
	return true
}

func (app *ReceiverApp) unregisterUIConnection() {
	app.mu.Lock()
	if app.uiClients > 0 {
		app.uiClients--
	}
	app.scheduleUIShutdownLocked()
	app.mu.Unlock()
}

func (app *ReceiverApp) scheduleUIShutdown() {
	app.mu.Lock()
	app.scheduleUIShutdownLocked()
	app.mu.Unlock()
}

func (app *ReceiverApp) scheduleUIShutdownLocked() {
	if app.shuttingDown || app.uiClients > 0 {
		return
	}
	if app.uiShutdownTimer != nil {
		app.uiShutdownTimer.Stop()
	}
	app.uiShutdownTimer = time.AfterFunc(app.uiDisconnectGrace, func() {
		app.mu.Lock()
		if app.shuttingDown || app.uiClients > 0 {
			app.mu.Unlock()
			return
		}
		app.shuttingDown = true
		app.uiShutdownTimer = nil
		app.mu.Unlock()
		app.shutdownRequestOnce.Do(func() { close(app.shutdownRequested) })
	})
}

func (app *ReceiverApp) snapshot() AppSnapshot {
	app.mu.Lock()
	defer app.mu.Unlock()
	logs := append([]LogItem{}, app.logs...)
	previewURL := ""
	if app.previewPath != "" {
		previewURL = fmt.Sprintf("/api/preview?v=%d", app.previewVersion)
	}
	return AppSnapshot{
		Config:         configView(app.config),
		ServerRunning:  app.serverRunning,
		ServerStatus:   app.serverStatus,
		RemoteBusy:     app.remoteBusy,
		RemoteStatus:   app.remoteStatus,
		PreviewURL:     previewURL,
		PreviewPath:    app.previewPath,
		PreviewVersion: app.previewVersion,
		PreviewCaption: app.previewCaption,
		Logs:           logs,
	}
}

func (app *ReceiverApp) beginShutdown() {
	app.mu.Lock()
	if app.shuttingDown {
		app.mu.Unlock()
		return
	}
	app.shuttingDown = true
	if app.uiShutdownTimer != nil {
		app.uiShutdownTimer.Stop()
		app.uiShutdownTimer = nil
	}
	app.mu.Unlock()
	app.shutdownRequestOnce.Do(func() { close(app.shutdownRequested) })
}

func simplifyLogMessage(message string) string {
	text := strings.TrimSpace(message)
	switch {
	case text == "":
		return ""
	case strings.HasPrefix(text, "LISTENING "):
		return "테더링 준비 완료"
	case strings.HasPrefix(text, "CONNECTED "):
		peer := strings.TrimPrefix(text, "CONNECTED ")
		host, _, err := net.SplitHostPort(peer)
		if err == nil {
			peer = host
		}
		return "P4 연결됨: " + peer
	case strings.HasPrefix(text, "FTP_CONNECTED "):
		peer := strings.TrimPrefix(text, "FTP_CONNECTED ")
		host, _, err := net.SplitHostPort(peer)
		if err == nil {
			peer = host
		}
		return "FTP 카메라 연결됨: " + peer
	case strings.HasPrefix(text, "SAVED "):
		filename := strings.TrimPrefix(text, "SAVED ")
		if index := strings.Index(filename, " ("); index >= 0 {
			filename = filename[:index]
		}
		return "사진 수신 완료: " + filename
	case strings.HasPrefix(text, "SKIP "):
		return ""
	case strings.HasPrefix(text, "CRC/size check failed"):
		return "사진 검증 실패 · 재전송 요청"
	case text == "AUTH_FAIL":
		return "P4 인증 실패"
	case text == "FTP_AUTH_FAIL":
		return "FTP 인증 실패"
	case strings.HasPrefix(text, "SERVER_ERROR "):
		if strings.Contains(text, "10048") || strings.Contains(strings.ToLower(text), "address already in use") {
			return "테더링 시작 실패 · 수신 포트 사용 중"
		}
		return "테더링 오류: " + strings.TrimPrefix(text, "SERVER_ERROR ")
	case strings.HasPrefix(text, "ERROR "):
		return "연결 오류: " + strings.TrimPrefix(text, "ERROR ")
	case strings.HasPrefix(text, "FTP_ERROR "):
		return "FTP 오류: " + strings.TrimPrefix(text, "FTP_ERROR ")
	case text == "STOPPED":
		return "테더링 중지"
	default:
		return text
	}
}

func (app *ReceiverApp) appendLogLocked(message string) {
	message = simplifyLogMessage(message)
	if message == "" {
		return
	}
	app.logs = append(app.logs, LogItem{Time: time.Now().Format("15:04:05"), Message: message})
	if len(app.logs) > 200 {
		app.logs = append([]LogItem(nil), app.logs[len(app.logs)-200:]...)
	}
}

func (app *ReceiverApp) report(message string) {
	app.mu.Lock()
	defer app.mu.Unlock()
	app.appendLogLocked(message)
	switch {
	case strings.HasPrefix(message, "LISTENING "):
		app.serverStatus = "Listening"
		app.serverLastError = ""
	case strings.HasPrefix(message, "SERVER_ERROR "):
		app.serverLastError = strings.TrimPrefix(message, "SERVER_ERROR ")
	case message == "STOPPED":
		app.serverStatus = "Stopped"
		app.serverRunning = false
		app.serverCancel = nil
	}
}

func (app *ReceiverApp) configSnapshot() Config {
	app.mu.Lock()
	defer app.mu.Unlock()
	return app.config
}

func (app *ReceiverApp) setupRequired() bool {
	return app.configSnapshot().NeedsSetup()
}

func (app *ReceiverApp) saved(path string) {
	app.mu.Lock()
	defer app.mu.Unlock()
	if isPreviewImage(path) {
		app.previewPath = path
		app.previewCaption = filepath.Base(path)
		app.previewVersion = time.Now().UnixNano()
	} else if isRawImage(path) {
		app.previewCaption = filepath.Base(path) + " · RAW 저장 완료 (미리보기 없음)"
	}
}

func (app *ReceiverApp) updateConfig(cfg Config) error {
	applyConfigDefaults(&cfg, app.appDir)
	cfg.ConfigVersion = currentConfigVersion
	cfg.ConfigPresent = true
	if _, err := parsePort(cfg.Port, "TCP 포트"); err != nil {
		return err
	}
	ftpPort, err := parsePort(cfg.FTP.Port, "FTP 포트")
	if err != nil {
		return err
	}
	passivePort, err := parsePort(cfg.FTP.PassivePort, "FTP 패시브 포트")
	if err != nil {
		return err
	}
	if ftpPort == passivePort {
		return errors.New("FTP 포트와 패시브 포트는 달라야 합니다")
	}
	app.configMu.Lock()
	defer app.configMu.Unlock()
	if err := saveConfig(app.configPath, cfg); err != nil {
		return fmt.Errorf("설정 저장 실패: %w", err)
	}
	app.mu.Lock()
	app.config = cfg
	if latest := findLatestImage(cfg.Output); latest != "" {
		app.previewPath = latest
		app.previewCaption = filepath.Base(latest)
		app.previewVersion = time.Now().UnixNano()
	}
	app.mu.Unlock()
	return nil
}

func receiverRuntimeConfigEqual(left, right Config) bool {
	return left.ReceiveMode == right.ReceiveMode &&
		left.Bind == right.Bind &&
		left.Port == right.Port &&
		left.FTP == right.FTP &&
		left.Output == right.Output &&
		left.Token == right.Token
}

func (app *ReceiverApp) updateConfigAndRestartServer(cfg Config) error {
	applyConfigDefaults(&cfg, app.appDir)
	if _, err := validateServerConfig(cfg); err != nil {
		return err
	}
	original := app.configSnapshot()
	app.mu.Lock()
	wasRunning := app.serverRunning
	app.mu.Unlock()
	if !wasRunning || receiverRuntimeConfigEqual(original, cfg) {
		return app.updateConfig(cfg)
	}

	app.stopServerAndWait(5 * time.Second)
	if err := app.updateConfig(cfg); err != nil {
		_ = app.startServer()
		return err
	}
	if err := app.startServer(); err != nil {
		_ = app.updateConfig(original)
		_ = app.startServer()
		return err
	}
	listenContext, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	err := app.waitServerListening(listenContext)
	cancel()
	if err == nil {
		return nil
	}

	app.stopServerAndWait(5 * time.Second)
	rollbackErr := app.updateConfig(original)
	if rollbackErr == nil {
		rollbackErr = app.startServer()
	}
	if rollbackErr != nil {
		return fmt.Errorf("새 수신 설정 적용 실패: %v; 이전 설정 복구 실패: %w", err, rollbackErr)
	}
	return fmt.Errorf("새 수신 설정 적용 실패하여 이전 설정으로 복구했습니다: %w", err)
}

func (app *ReceiverApp) startServer() error {
	app.mu.Lock()
	if app.shuttingDown {
		app.mu.Unlock()
		return errors.New("앱이 종료 중입니다")
	}
	if app.serverRunning {
		app.mu.Unlock()
		return nil
	}
	cfg := app.config
	app.mu.Unlock()
	port, err := validateServerConfig(cfg)
	if err != nil {
		return err
	}
	ctx, cancel := context.WithCancel(context.Background())
	var server receiveServer
	if cfg.ReceiveMode == receiveModeFTP {
		passivePort, parseErr := parsePort(cfg.FTP.PassivePort, "FTP 패시브 포트")
		if parseErr != nil {
			cancel()
			return parseErr
		}
		server = &FTPServer{
			Bind:        cfg.Bind,
			Port:        port,
			PassivePort: passivePort,
			Output:      cfg.Output,
			Username:    cfg.FTP.Username,
			Password:    cfg.FTP.Password,
			Report:      app.report,
			Saved:       app.saved,
		}
	} else {
		server = &ReceiverServer{
			Bind:    cfg.Bind,
			Port:    port,
			Output:  cfg.Output,
			Token:   cfg.Token,
			Journal: app.journal,
			Report:  app.report,
			Saved:   app.saved,
		}
	}
	app.mu.Lock()
	if app.serverRunning {
		app.mu.Unlock()
		cancel()
		return nil
	}
	app.serverCancel = cancel
	done := make(chan struct{})
	app.serverDone = done
	app.serverRunning = true
	app.serverStatus = "Starting…"
	app.mu.Unlock()
	go func() {
		if err := server.Run(ctx); err != nil && ctx.Err() == nil {
			log.Printf("receiver server: %v", err)
		}
		close(done)
		app.mu.Lock()
		if app.serverDone == done {
			app.serverDone = nil
		}
		app.mu.Unlock()
	}()
	return nil
}

func (app *ReceiverApp) stopServerAndWait(timeout time.Duration) {
	app.mu.Lock()
	cancel := app.serverCancel
	done := app.serverDone
	if cancel != nil {
		app.serverStatus = "Stopping…"
	}
	app.mu.Unlock()
	if cancel != nil {
		cancel()
	}
	if done == nil {
		return
	}
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case <-done:
	case <-timer.C:
	}
}

func (app *ReceiverApp) isShuttingDown() bool {
	app.mu.Lock()
	defer app.mu.Unlock()
	return app.shuttingDown
}

func (app *ReceiverApp) stopServer() {
	app.mu.Lock()
	cancel := app.serverCancel
	if cancel != nil {
		app.serverStatus = "Stopping…"
	}
	app.mu.Unlock()
	if cancel != nil {
		cancel()
	}
}

func (app *ReceiverApp) runRemote(command string) error {
	app.mu.Lock()
	if app.shuttingDown {
		app.mu.Unlock()
		return errors.New("앱이 종료 중입니다")
	}
	if app.remoteBusy {
		app.mu.Unlock()
		return errors.New("다른 원격 작업이 진행 중입니다")
	}
	cfg := app.config
	app.mu.Unlock()
	settings, err := validateRemoteSettings(cfg)
	if err != nil {
		return err
	}
	if _, ok := commandCodes[command]; !ok {
		return errors.New("지원하지 않는 원격 명령입니다")
	}
	app.mu.Lock()
	app.remoteBusy = true
	app.remoteStatus = "명령 전송 중…"
	app.mu.Unlock()
	go func() {
		results, sendErr := sendRemoteCommand(settings, command, 0)
		label := map[string]string{
			"aperture-up": "조리개 +", "aperture-down": "조리개 −", "shoot": "촬영",
		}[command]
		app.mu.Lock()
		defer app.mu.Unlock()
		app.remoteBusy = false
		if sendErr != nil {
			app.remoteStatus = "리모컨 오류"
			app.appendLogLocked("리모컨 오류: " + sendErr.Error())
			return
		}
		status := "No ACK"
		for _, ack := range results {
			if ack != nil {
				status = ackResultNames[ack.Result]
			}
		}
		if status == "ACCEPTED" || status == "DUPLICATE" {
			app.remoteStatus = "명령 전달 완료"
			app.appendLogLocked(label + " 명령 전달 완료")
		} else if status == "No ACK" {
			app.remoteStatus = "P4 응답 없음"
			app.appendLogLocked(label + " 명령: P4 응답 없음")
		} else {
			app.remoteStatus = "명령 결과: " + status
			app.appendLogLocked(label + " 명령 거부됨: " + status)
		}
	}()
	return nil
}

func (app *ReceiverApp) runS3Provision(automatic bool) error {
	app.mu.Lock()
	if app.shuttingDown {
		app.mu.Unlock()
		return errors.New("앱이 종료 중입니다")
	}
	if app.remoteBusy {
		app.mu.Unlock()
		return errors.New("다른 원격 작업이 진행 중입니다")
	}
	cfg := app.config
	app.mu.Unlock()
	settings, err := validateRemoteSettings(cfg)
	if err != nil {
		return err
	}
	configPort, err := parsePort(cfg.S3Sender.ConfigPort, "S3 config UDP 포트")
	if err != nil {
		return err
	}
	app.mu.Lock()
	app.remoteBusy = true
	app.remoteStatus = "S3 연결 중…"
	app.mu.Unlock()
	go func() {
		var destination net.IP
		discovery, discoveryErr := discoverS3(configPort, settings.Timeout, nil, settings.Key)
		if discoveryErr == nil {
			settings.SenderID = discovery.Discovery.SenderID
			destination = discovery.Peer.IP
		}
		result, provisionErr := provisionS3Target(settings, configPort, 3, destination)
		app.mu.Lock()
		app.remoteBusy = false
		if provisionErr != nil {
			if errors.Is(provisionErr, errNoS3ACK) {
				app.remoteStatus = "S3 ACK 미확인"
			} else {
				app.remoteStatus = "S3 설정 실패"
			}
			if !automatic && errors.Is(provisionErr, errNoS3ACK) {
				app.appendLogLocked("S3 설정 전송됨 · ACK 미확인")
			} else if !automatic {
				app.appendLogLocked("S3 설정 실패: " + provisionErr.Error())
			}
			app.mu.Unlock()
			if automatic {
				time.AfterFunc(5*time.Second, func() { _ = app.runS3Provision(true) })
			}
			return
		}
		if result.ACK.Result != 0 {
			app.remoteStatus = fmt.Sprintf("S3 설정 거부됨 (%d)", result.ACK.Result)
			app.appendLogLocked(app.remoteStatus)
			app.mu.Unlock()
			return
		}
		app.remoteStatus = "S3 → " + result.ACK.TargetIP.String()
		app.appendLogLocked(fmt.Sprintf(
			"S3 연결 완료: %s → P4 %s (PC %s)",
			result.Peer.IP, result.ACK.TargetIP, result.LocalIP,
		))
		app.mu.Unlock()
		if discoveryErr == nil {
			updated := app.configSnapshot()
			updated.S3Sender.SenderID = TextValue(fmt.Sprintf("0x%08x", settings.SenderID))
			if err := app.updateConfig(updated); err != nil {
				app.mu.Lock()
				app.appendLogLocked("S3 Sender ID 저장 실패: " + err.Error())
				app.mu.Unlock()
			}
		}
	}()
	return nil
}

func requestIsLocal(request *http.Request) bool {
	host, _, err := net.SplitHostPort(request.RemoteAddr)
	if err != nil || !net.ParseIP(host).IsLoopback() {
		return false
	}
	requestHost := request.Host
	if strings.Contains(requestHost, ":") {
		requestHost, _, err = net.SplitHostPort(requestHost)
		if err != nil {
			return false
		}
	}
	return net.ParseIP(requestHost).IsLoopback() || strings.EqualFold(requestHost, "localhost")
}

func writeJSON(writer http.ResponseWriter, status int, value any) {
	writer.Header().Set("Content-Type", "application/json; charset=utf-8")
	writer.Header().Set("Cache-Control", "no-store")
	writer.WriteHeader(status)
	_ = json.NewEncoder(writer).Encode(value)
}

func decodeJSON(request *http.Request, target any) error {
	if !strings.HasPrefix(request.Header.Get("Content-Type"), "application/json") {
		return errors.New("Content-Type must be application/json")
	}
	decoder := json.NewDecoder(io.LimitReader(request.Body, 1024*1024))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(target); err != nil {
		return err
	}
	return nil
}

func (app *ReceiverApp) routes() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("/", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) {
			http.Error(writer, "local access only", http.StatusForbidden)
			return
		}
		name := strings.TrimPrefix(request.URL.Path, "/")
		if name == "" {
			name = "index.html"
		}
		if strings.Contains(name, "..") {
			http.NotFound(writer, request)
			return
		}
		data, err := webFiles.ReadFile("web/" + name)
		if err != nil {
			http.NotFound(writer, request)
			return
		}
		if contentType := mime.TypeByExtension(filepath.Ext(name)); contentType != "" {
			writer.Header().Set("Content-Type", contentType)
		}
		writer.Header().Set("Cache-Control", "no-cache")
		_, _ = writer.Write(data)
	})
	mux.HandleFunc("/api/state", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) {
			http.Error(writer, "local access only", http.StatusForbidden)
			return
		}
		if request.Method != http.MethodGet {
			http.Error(writer, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		writeJSON(writer, http.StatusOK, app.snapshot())
	})
	mux.HandleFunc("/api/lifecycle", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) {
			http.Error(writer, "local access only", http.StatusForbidden)
			return
		}
		if request.Method != http.MethodGet {
			http.Error(writer, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		flusher, ok := writer.(http.Flusher)
		if !ok {
			http.Error(writer, "streaming unsupported", http.StatusInternalServerError)
			return
		}
		if !app.registerUIConnection() {
			http.Error(writer, "app is shutting down", http.StatusServiceUnavailable)
			return
		}
		defer app.unregisterUIConnection()
		writer.Header().Set("Content-Type", "text/event-stream")
		writer.Header().Set("Cache-Control", "no-store")
		writer.Header().Set("Connection", "keep-alive")
		writer.WriteHeader(http.StatusOK)
		_, _ = io.WriteString(writer, "event: ready\ndata: {}\n\n")
		flusher.Flush()

		ticker := time.NewTicker(time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-request.Context().Done():
				return
			case <-ticker.C:
				if _, err := io.WriteString(writer, ": keepalive\n\n"); err != nil {
					return
				}
				flusher.Flush()
			}
		}
	})
	mux.HandleFunc("/api/ui/closing", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		app.scheduleUIShutdown()
		writeJSON(writer, http.StatusAccepted, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/config", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		var update ConfigUpdate
		if err := decodeJSON(request, &update); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		cfg := update.apply(app.configSnapshot())
		if err := app.updateConfigAndRestartServer(cfg); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(writer, http.StatusOK, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/server/start", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		if err := app.startServer(); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(writer, http.StatusOK, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/server/stop", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		app.stopServer()
		writeJSON(writer, http.StatusOK, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/remote", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		var body struct {
			Command string `json:"command"`
		}
		if err := decodeJSON(request, &body); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		if err := app.runRemote(body.Command); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(writer, http.StatusAccepted, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/s3", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodPost {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		if err := app.runS3Provision(false); err != nil {
			writeJSON(writer, http.StatusBadRequest, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(writer, http.StatusAccepted, map[string]bool{"ok": true})
	})
	mux.HandleFunc("/api/preview", func(writer http.ResponseWriter, request *http.Request) {
		if !requestIsLocal(request) || request.Method != http.MethodGet {
			http.Error(writer, "not allowed", http.StatusForbidden)
			return
		}
		app.mu.Lock()
		path := app.previewPath
		app.mu.Unlock()
		if path == "" {
			http.NotFound(writer, request)
			return
		}
		writer.Header().Set("Cache-Control", "no-store")
		http.ServeFile(writer, request, path)
	})
	return mux
}

func (app *ReceiverApp) runWebUI(address string, open bool) error {
	listener, err := net.Listen("tcp4", address)
	if err != nil {
		return err
	}
	url := "http://" + listener.Addr().String() + "/"
	fmt.Printf("WEB_UI %s\n", url)
	if open {
		if err := openBrowser(url); err != nil {
			log.Printf("브라우저 자동 실행 실패: %v", err)
		}
	}
	go func() {
		time.Sleep(400 * time.Millisecond)
		if app.isShuttingDown() || app.setupRequired() {
			return
		}
		if err := app.startServer(); err == nil {
			time.Sleep(800 * time.Millisecond)
			if app.isShuttingDown() {
				return
			}
			_ = app.runS3Provision(true)
		}
	}()
	httpServer := &http.Server{
		Handler:           app.routes(),
		ReadHeaderTimeout: 5 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	go func() {
		<-app.shutdownRequested
		app.stopServer()
		shutdownContext, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_ = httpServer.Shutdown(shutdownContext)
	}()
	err = httpServer.Serve(listener)
	if errors.Is(err, http.ErrServerClosed) {
		app.stopServerAndWait(5 * time.Second)
		return nil
	}
	return err
}

func determineAppDir() string {
	executable, err := os.Executable()
	if err == nil {
		executable, _ = filepath.Abs(executable)
		if !strings.Contains(strings.ToLower(executable), strings.ToLower(filepath.Join(os.TempDir(), "go-build"))) {
			return filepath.Dir(executable)
		}
	}
	workingDirectory, err := os.Getwd()
	if err == nil {
		return workingDirectory
	}
	return "."
}

func parseWebAddress(value string) (string, error) {
	host, portText, err := net.SplitHostPort(value)
	if err != nil {
		return "", err
	}
	if host != "127.0.0.1" && host != "localhost" && host != "::1" {
		return "", errors.New("웹 UI는 loopback 주소에만 바인드할 수 있습니다")
	}
	port, err := strconv.Atoi(portText)
	if err != nil || port < 0 || port > 65535 {
		return "", errors.New("잘못된 웹 UI 포트입니다")
	}
	return value, nil
}
