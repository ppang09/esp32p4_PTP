//go:build windows

package main

import (
	"context"
	"fmt"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/lxn/walk"
	. "github.com/lxn/walk/declarative"
)

type nativeUI struct {
	app *ReceiverApp
	mw  *walk.MainWindow

	preview      *walk.ImageView
	previewLabel *walk.Label
	p4Status     *walk.Label
	wifiStatus   *walk.Label
	serverStatus *walk.Label
	s3Status     *walk.Label
	logEdit      *walk.TextEdit

	previewImage   walk.Image
	previewVersion int64
	logCount       int
	closing        atomic.Bool

	deviceMu         sync.Mutex
	device           *P4ProvisionDevice
	nextUSBProbe     time.Time
	usbProbeFailures int
	usbProbeRunning  atomic.Bool
}

func (app *ReceiverApp) runNativeUI() error {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()

	ui := &nativeUI{app: app}
	var windowIcon Property
	if icon, err := walk.NewIconFromResourceId(2); err == nil {
		windowIcon = icon
	}
	window := MainWindow{
		AssignTo: &ui.mw,
		Title:    "Canon Tether Receiver",
		Icon:     windowIcon,
		Size:     Size{Width: 1280, Height: 820},
		MinSize:  Size{Width: 960, Height: 640},
		Layout:   VBox{Margins: Margins{Left: 10, Top: 10, Right: 10, Bottom: 10}},
		Children: []Widget{
			HSplitter{HandleWidth: 5, Children: []Widget{
				Composite{StretchFactor: 4, Layout: VBox{}, Children: []Widget{
					Composite{Layout: HBox{MarginsZero: true}, Children: []Widget{
						Label{Text: "Canon Tether", Font: Font{PointSize: 13, Bold: true}},
						HSpacer{},
						Label{AssignTo: &ui.previewLabel, Text: "이미지 수신 대기 중"},
					}},
					ImageView{AssignTo: &ui.preview, StretchFactor: 1, Mode: ImageViewModeShrink},
				}},
				Composite{StretchFactor: 1, MinSize: Size{Width: 245}, Layout: VBox{}, Children: []Widget{
					GroupBox{Title: "SYSTEM", Layout: Grid{Columns: 2}, Children: []Widget{
						Label{Text: "P4 USB"}, Label{AssignTo: &ui.p4Status, Text: "연결 안 됨"},
						Label{Text: "Wi-Fi"}, Label{AssignTo: &ui.wifiStatus, Text: "미설정"},
						Label{Text: "Receiver"}, Label{AssignTo: &ui.serverStatus, Text: "중지됨"},
						Label{Text: "S3"}, Label{AssignTo: &ui.s3Status, Text: "선택 기능"},
					}},
					GroupBox{Title: "ACTIVITY", StretchFactor: 1, Layout: VBox{}, Children: []Widget{
						TextEdit{AssignTo: &ui.logEdit, ReadOnly: true, VScroll: true, StretchFactor: 1},
					}},
					PushButton{Text: "⚙  설정", OnClicked: ui.openSettings},
				}},
			}},
		},
	}
	if err := window.Create(); err != nil {
		return err
	}
	ui.refresh()

	done := make(chan struct{})
	ui.mw.Closing().Attach(func(canceled *bool, reason walk.CloseReason) {
		if ui.closing.Swap(true) {
			return
		}
		close(done)
		app.beginShutdown()
		app.stopServerAndWait(5 * time.Second)
		ui.closeProvisionDevice()
		if ui.previewImage != nil {
			ui.previewImage.Dispose()
			ui.previewImage = nil
		}
	})
	go ui.poll(done)
	go func() {
		time.Sleep(250 * time.Millisecond)
		if ui.closing.Load() {
			return
		}
		ui.mw.Synchronize(func() {
			if app.setupRequired() {
				ui.runSetupWizard()
				return
			}
			ui.startConfiguredServices()
		})
	}()
	ui.mw.Run()
	return nil
}

func (ui *nativeUI) setProvisionDevice(device *P4ProvisionDevice) {
	ui.deviceMu.Lock()
	old := ui.device
	ui.device = device
	ui.nextUSBProbe = time.Now().Add(2 * time.Second)
	ui.usbProbeFailures = 0
	ui.deviceMu.Unlock()
	if old != nil && old != device {
		_ = old.Close()
	}
}

func (ui *nativeUI) provisionDevice() *P4ProvisionDevice {
	ui.deviceMu.Lock()
	defer ui.deviceMu.Unlock()
	return ui.device
}

func (ui *nativeUI) closeProvisionDevice() {
	ui.deviceMu.Lock()
	device := ui.device
	ui.device = nil
	ui.deviceMu.Unlock()
	if device != nil {
		_ = device.Close()
	}
}

func (ui *nativeUI) probeProvisionDevice() {
	ui.deviceMu.Lock()
	device := ui.device
	if device == nil || time.Now().Before(ui.nextUSBProbe) || ui.usbProbeRunning.Swap(true) {
		ui.deviceMu.Unlock()
		return
	}
	ui.nextUSBProbe = time.Now().Add(3 * time.Second)
	ui.deviceMu.Unlock()
	go func() {
		defer ui.usbProbeRunning.Store(false)
		ctx, cancel := context.WithTimeout(context.Background(), time.Second)
		_, err := device.Status(ctx)
		cancel()
		ui.deviceMu.Lock()
		defer ui.deviceMu.Unlock()
		if ui.device != device {
			return
		}
		if err == nil {
			ui.usbProbeFailures = 0
			return
		}
		ui.usbProbeFailures++
		if ui.usbProbeFailures >= 2 {
			ui.device = nil
			_ = device.Close()
		}
	}()
}

func (ui *nativeUI) startConfiguredServices() {
	if err := ui.app.startServer(); err != nil {
		ui.showError("수신 시작 실패", err)
		return
	}
	time.AfterFunc(800*time.Millisecond, func() {
		if !ui.closing.Load() {
			_ = ui.app.runS3Provision(true)
		}
	})
}

func (ui *nativeUI) poll(done <-chan struct{}) {
	ticker := time.NewTicker(300 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return
		case <-ticker.C:
			if ui.closing.Load() {
				return
			}
			ui.mw.Synchronize(func() {
				if !ui.closing.Load() {
					ui.refresh()
				}
			})
		}
	}
}

func (ui *nativeUI) refresh() {
	ui.probeProvisionDevice()
	snapshot := ui.app.snapshot()
	cfg := ui.app.configSnapshot()
	serverStatus := localServerStatus(snapshot.ServerStatus)
	if snapshot.ServerStatus == "Listening" && cfg.ReceiveMode == receiveModeFTP {
		serverStatus = "FTP 수신 대기 중"
	}
	ui.serverStatus.SetText(serverStatus)
	ui.s3Status.SetText(snapshot.RemoteStatus)
	if ui.provisionDevice() != nil {
		ui.p4Status.SetText("USB 연결됨")
	} else if cfg.P4DeviceID != "" {
		ui.p4Status.SetText("설정됨 · USB 선택")
	} else {
		ui.p4Status.SetText("미설정")
	}
	if cfg.P4SSID != "" {
		if cfg.P4Remote.Host != "" {
			ui.wifiStatus.SetText(cfg.P4SSID + " · " + cfg.P4Remote.Host)
		} else {
			ui.wifiStatus.SetText(cfg.P4SSID + " · 설정됨")
		}
	} else {
		ui.wifiStatus.SetText("미설정")
	}
	if snapshot.PreviewCaption != "" {
		ui.previewLabel.SetText(snapshot.PreviewCaption)
	}
	if snapshot.PreviewPath != "" && snapshot.PreviewVersion != ui.previewVersion {
		image, err := walk.NewImageFromFileForDPI(snapshot.PreviewPath, ui.mw.DPI())
		if err == nil {
			old := ui.previewImage
			if ui.preview.SetImage(image) == nil {
				ui.previewImage = image
				ui.previewVersion = snapshot.PreviewVersion
				if old != nil {
					old.Dispose()
				}
			} else {
				image.Dispose()
			}
		}
	}
	if len(snapshot.Logs) != ui.logCount {
		start := 0
		if len(snapshot.Logs) > 12 {
			start = len(snapshot.Logs) - 12
		}
		lines := make([]string, 0, len(snapshot.Logs)-start)
		for _, item := range snapshot.Logs[start:] {
			lines = append(lines, fmt.Sprintf("%s  %s", item.Time, item.Message))
		}
		text := strings.Join(lines, "\r\n")
		ui.logEdit.SetText(text)
		ui.logEdit.SetTextSelection(len(text), len(text))
		ui.logCount = len(snapshot.Logs)
	}
}

type setupWizard struct {
	ui       *nativeUI
	dialog   *walk.Dialog
	status   *walk.Label
	comCombo *walk.ComboBox
	wifi     *walk.ComboBox
	password *walk.LineEdit
	output   *walk.LineEdit
	progress *walk.Label
	retry    *walk.PushButton
	scan     *walk.PushButton
	finish   *walk.PushButton

	ports    []string
	networks []P4WiFiNetwork
	device   *P4ProvisionDevice
	busy     atomic.Bool
}

func (ui *nativeUI) runSetupWizard() {
	wizard := &setupWizard{ui: ui}
	cfg := ui.app.configSnapshot()
	var cancelButton *walk.PushButton
	definition := Dialog{
		AssignTo:      &wizard.dialog,
		Title:         "Canon Tether 최초 설정",
		MinSize:       Size{Width: 600, Height: 480},
		Layout:        VBox{Margins: Margins{Left: 14, Top: 14, Right: 14, Bottom: 14}},
		DefaultButton: &wizard.finish,
		CancelButton:  &cancelButton,
		Children: []Widget{
			Label{Text: "ESP32-P4를 PC programming USB-C에 연결하십시오.", Font: Font{Bold: true}},
			GroupBox{Title: "1. P4 검색", Layout: Grid{Columns: 3}, Children: []Widget{
				Label{Text: "장치"}, Label{AssignTo: &wizard.status, Text: "자동 검색 준비", ColumnSpan: 2},
				Label{Text: "고급 COM"}, ComboBox{AssignTo: &wizard.comCombo, Model: []string{}, ColumnSpan: 1},
				PushButton{AssignTo: &wizard.retry, Text: "다시 검색", OnClicked: wizard.searchSelected},
			}},
			GroupBox{Title: "2. Wi-Fi", Layout: Grid{Columns: 3}, Children: []Widget{
				Label{Text: "네트워크"}, ComboBox{AssignTo: &wizard.wifi, Model: []string{}, ColumnSpan: 1},
				PushButton{AssignTo: &wizard.scan, Text: "목록 새로고침", OnClicked: wizard.scanWiFi},
				Label{Text: "비밀번호"}, LineEdit{AssignTo: &wizard.password, PasswordMode: true, ColumnSpan: 2},
			}},
			GroupBox{Title: "3. 사진 저장", Layout: Grid{Columns: 3}, Children: []Widget{
				Label{Text: "저장 폴더"}, LineEdit{AssignTo: &wizard.output, Text: cfg.Output},
				PushButton{Text: "찾아보기", OnClicked: wizard.browseOutput},
			}},
			GroupBox{Title: "연결 검사", Layout: VBox{}, Children: []Widget{
				Label{AssignTo: &wizard.progress, Text: "P4 검색 → Wi-Fi → Receiver 인증 순서로 검사합니다."},
			}},
			Composite{Layout: HBox{}, Children: []Widget{
				HSpacer{},
				PushButton{AssignTo: &wizard.finish, Text: "설정 및 연결 검사", OnClicked: wizard.complete},
				PushButton{AssignTo: &cancelButton, Text: "취소", OnClicked: func() { wizard.dialog.Cancel() }},
			}},
		},
	}
	go func() {
		for wizard.dialog == nil {
			time.Sleep(20 * time.Millisecond)
		}
		time.Sleep(80 * time.Millisecond)
		wizard.dialog.Synchronize(wizard.searchAutomatic)
	}()
	_, err := definition.Run(ui.mw)
	if err != nil {
		ui.showError("Setup Wizard 오류", err)
	}
	if wizard.device != nil && wizard.device != ui.provisionDevice() {
		_ = wizard.device.Close()
	}
}

func (wizard *setupWizard) setBusy(busy bool) bool {
	if busy && wizard.busy.Swap(true) {
		return false
	}
	if !busy {
		wizard.busy.Store(false)
	}
	wizard.retry.SetEnabled(!busy)
	wizard.scan.SetEnabled(!busy && wizard.device != nil)
	wizard.finish.SetEnabled(!busy && wizard.device != nil && len(wizard.networks) > 0)
	return true
}

func (wizard *setupWizard) searchAutomatic() {
	wizard.search("")
}

func (wizard *setupWizard) searchSelected() {
	manual := ""
	index := wizard.comCombo.CurrentIndex()
	if index >= 0 && index < len(wizard.ports) {
		manual = wizard.ports[index]
	}
	wizard.search(manual)
}

func (wizard *setupWizard) search(manual string) {
	if !wizard.setBusy(true) {
		return
	}
	wizard.status.SetText("검색 중… COM open 후 HELLO 확인")
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		device, ports, err := findP4Device(ctx, manual)
		wizard.dialog.Synchronize(func() {
			wizard.ports = ports
			_ = wizard.comCombo.SetModel(ports)
			if err != nil {
				wizard.status.SetText("찾지 못함: " + err.Error())
				wizard.progress.SetText("COM을 확인하고 다시 검색하십시오.")
				wizard.setBusy(false)
				return
			}
			if wizard.device != nil {
				_ = wizard.device.Close()
			}
			wizard.device = device
			wizard.status.SetText(fmt.Sprintf("✓ %s · %s", device.Hello.DeviceID, device.PortName))
			wizard.setBusy(false)
			wizard.scanWiFi()
		})
	}()
}

func (wizard *setupWizard) scanWiFi() {
	if wizard.device == nil || !wizard.setBusy(true) {
		return
	}
	wizard.progress.SetText("P4/ESP32-C6가 주변 2.4 GHz Wi-Fi를 검색 중…")
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
		defer cancel()
		networks, err := wizard.device.ScanWiFi(ctx)
		wizard.dialog.Synchronize(func() {
			if err != nil {
				wizard.progress.SetText("Wi-Fi 검색 실패: " + describeProvisionError(err))
				wizard.setBusy(false)
				return
			}
			wizard.networks = networks
			labels := make([]string, len(networks))
			for index, network := range networks {
				labels[index] = fmt.Sprintf("%s   %d dBm   ch %d", network.SSID, network.RSSI, network.Channel)
			}
			_ = wizard.wifi.SetModel(labels)
			if len(labels) > 0 {
				wizard.wifi.SetCurrentIndex(0)
				wizard.progress.SetText("Wi-Fi를 선택하고 비밀번호를 입력하십시오.")
			} else {
				wizard.progress.SetText("검색된 Wi-Fi가 없습니다.")
			}
			wizard.setBusy(false)
		})
	}()
}

func (wizard *setupWizard) browseOutput() {
	dialog := new(walk.FileDialog)
	dialog.Title = "수신 파일 저장 폴더 선택"
	dialog.InitialDirPath = wizard.output.Text()
	accepted, err := dialog.ShowBrowseFolder(wizard.dialog)
	if err != nil {
		wizard.ui.showError("폴더 선택 실패", err)
		return
	}
	if accepted {
		wizard.output.SetText(dialog.FilePath)
	}
}

func (wizard *setupWizard) complete() {
	index := wizard.wifi.CurrentIndex()
	if wizard.device == nil || index < 0 || index >= len(wizard.networks) {
		wizard.ui.showError("설정 확인", fmt.Errorf("P4와 Wi-Fi를 먼저 선택하세요"))
		return
	}
	if !wizard.setBusy(true) {
		return
	}
	input := SetupInput{
		SSID: wizard.networks[index].SSID, Password: wizard.password.Text(),
		Output: strings.TrimSpace(wizard.output.Text()),
	}
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
		defer cancel()
		result, err := wizard.ui.app.completeFirstRunSetup(ctx, wizard.device, input, func(progress SetupProgress) {
			wizard.dialog.Synchronize(func() { wizard.progress.SetText(progress.Message) })
		})
		wizard.dialog.Synchronize(func() {
			if err != nil {
				wizard.progress.SetText("✕ " + err.Error())
				wizard.setBusy(false)
				return
			}
			wizard.password.SetText("")
			wizard.ui.setProvisionDevice(wizard.device)
			wizard.progress.SetText(fmt.Sprintf("✓ 완료 · P4 %s · PC %s", result.P4IPv4, result.PCIPv4))
			if result.RemoteAvailable {
				_ = wizard.ui.app.runS3Provision(true)
			}
			wizard.dialog.Accept()
		})
	}()
}

func (ui *nativeUI) openSettings() {
	cfg := ui.app.configSnapshot()
	var dialog *walk.Dialog
	var receiveMode *walk.ComboBox
	var output, bind, port, manualIP, p4Host, p4Port, p4Key *walk.LineEdit
	var ftpPort, ftpPassivePort, ftpUsername, ftpPassword *walk.LineEdit
	var senderID, repeat, timeout, configPort *walk.LineEdit
	var saveButton, cancelButton *walk.PushButton
	rerunSetup := false

	save := func() bool {
		updated := ui.app.configSnapshot()
		if receiveMode.CurrentIndex() == 1 {
			updated.ReceiveMode = receiveModeFTP
		} else {
			updated.ReceiveMode = receiveModeTCP
		}
		updated.Output = strings.TrimSpace(output.Text())
		updated.Bind = strings.TrimSpace(bind.Text())
		updated.Port = TextValue(strings.TrimSpace(port.Text()))
		updated.FTP.Port = TextValue(strings.TrimSpace(ftpPort.Text()))
		updated.FTP.PassivePort = TextValue(strings.TrimSpace(ftpPassivePort.Text()))
		updated.FTP.Username = strings.TrimSpace(ftpUsername.Text())
		if ftpPassword.Text() != "" {
			updated.FTP.Password = ftpPassword.Text()
		}
		updated.ManualPCIPv4 = strings.TrimSpace(manualIP.Text())
		updated.P4Remote.Host = strings.TrimSpace(p4Host.Text())
		updated.P4Remote.Port = TextValue(strings.TrimSpace(p4Port.Text()))
		if p4Key.Text() != "" {
			updated.P4Remote.Key = p4Key.Text()
		}
		updated.S3Sender.SenderID = TextValue(strings.TrimSpace(senderID.Text()))
		updated.S3Sender.Repeat = TextValue(strings.TrimSpace(repeat.Text()))
		updated.S3Sender.Timeout = TextValue(strings.TrimSpace(timeout.Text()))
		updated.S3Sender.ConfigPort = TextValue(strings.TrimSpace(configPort.Text()))
		if err := ui.app.updateConfigAndRestartServer(updated); err != nil {
			ui.showError("설정 저장 실패", err)
			return false
		}
		if !ui.app.snapshot().ServerRunning && !ui.app.setupRequired() {
			if err := ui.app.startServer(); err != nil {
				ui.showError("수신 시작 실패", err)
				return false
			}
			ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
			err := ui.app.waitServerListening(ctx)
			cancel()
			if err != nil {
				ui.showError("수신 시작 실패", err)
				return false
			}
		}
		return true
	}
	receiveModeIndex := 0
	if cfg.ReceiveMode == receiveModeFTP {
		receiveModeIndex = 1
	}
	passwordCue := "필수"
	if cfg.FTP.Password != "" {
		passwordCue = "설정됨 · 변경할 때만 입력"
	}

	definition := Dialog{
		AssignTo:      &dialog,
		Title:         "Settings / Advanced",
		MinSize:       Size{Width: 700, Height: 700},
		Layout:        VBox{},
		DefaultButton: &saveButton,
		CancelButton:  &cancelButton,
		Children: []Widget{
			GroupBox{Title: "General", Layout: Grid{Columns: 3}, Children: []Widget{
				Label{Text: "사진 저장 폴더"}, LineEdit{AssignTo: &output, Text: cfg.Output},
				PushButton{Text: "찾아보기", OnClicked: func() {
					chooser := new(walk.FileDialog)
					chooser.InitialDirPath = output.Text()
					if ok, err := chooser.ShowBrowseFolder(dialog); err == nil && ok {
						output.SetText(chooser.FilePath)
					}
				}},
			}},
			GroupBox{Title: "Network / Receiver", Layout: Grid{Columns: 4}, Children: []Widget{
				Label{Text: "수신 방식"}, ComboBox{
					AssignTo: &receiveMode, Model: []string{"TCP (ESP32-P4)", "FTP (Canon 5D Mark IV)"},
					CurrentIndex: receiveModeIndex, ColumnSpan: 3,
				},
				Label{Text: "Bind"}, LineEdit{AssignTo: &bind, Text: cfg.Bind},
				Label{Text: "TCP port"}, LineEdit{AssignTo: &port, Text: string(cfg.Port)},
				Label{Text: "FTP 사용자"}, LineEdit{AssignTo: &ftpUsername, Text: cfg.FTP.Username},
				Label{Text: "FTP port"}, LineEdit{AssignTo: &ftpPort, Text: string(cfg.FTP.Port)},
				Label{Text: "FTP 비밀번호"}, LineEdit{
					AssignTo: &ftpPassword, PasswordMode: true, CueBanner: passwordCue,
				},
				Label{Text: "Passive port"}, LineEdit{AssignTo: &ftpPassivePort, Text: string(cfg.FTP.PassivePort)},
				Label{
					Text:       "FTP는 일반 FTP입니다. 카메라 Passive mode 사용 시 FTP/Passive 두 포트를 방화벽에서 허용하세요.",
					ColumnSpan: 4,
				},
				Label{Text: "수동 PC IPv4"}, LineEdit{AssignTo: &manualIP, Text: cfg.ManualPCIPv4, ColumnSpan: 3},
			}},
			GroupBox{Title: "P4 / S3 Remote", Layout: Grid{Columns: 4}, Children: []Widget{
				Label{Text: "P4 host"}, LineEdit{AssignTo: &p4Host, Text: cfg.P4Remote.Host},
				Label{Text: "UDP port"}, LineEdit{AssignTo: &p4Port, Text: string(cfg.P4Remote.Port)},
				Label{Text: "HMAC key (변경 시만 입력)"}, LineEdit{AssignTo: &p4Key, PasswordMode: true, ColumnSpan: 3},
				Label{Text: "Sender ID"}, LineEdit{AssignTo: &senderID, Text: string(cfg.S3Sender.SenderID)},
				Label{Text: "Repeat"}, LineEdit{AssignTo: &repeat, Text: string(cfg.S3Sender.Repeat)},
				Label{Text: "Timeout"}, LineEdit{AssignTo: &timeout, Text: string(cfg.S3Sender.Timeout)},
				Label{Text: "S3 port"}, LineEdit{AssignTo: &configPort, Text: string(cfg.S3Sender.ConfigPort)},
				Composite{ColumnSpan: 4, Layout: HBox{}, Children: []Widget{
					PushButton{Text: "조리개 −", OnClicked: func() {
						if save() {
							_ = ui.app.runRemote("aperture-down")
						}
					}},
					PushButton{Text: "조리개 +", OnClicked: func() {
						if save() {
							_ = ui.app.runRemote("aperture-up")
						}
					}},
					PushButton{Text: "촬영", OnClicked: func() {
						if save() {
							_ = ui.app.runRemote("shoot")
						}
					}},
					PushButton{Text: "S3 다시 설정", OnClicked: func() {
						if save() {
							_ = ui.app.runS3Provision(false)
						}
					}},
				}},
			}},
			GroupBox{Title: "Provisioning / Security", Layout: HBox{}, Children: []Widget{
				PushButton{Text: "장치 설정 다시 실행", OnClicked: func() {
					if receiveMode.CurrentIndex() == 1 {
						ui.showError("장치 설정", fmt.Errorf("ESP32-P4 장치 설정은 TCP 수신 방식을 선택한 뒤 실행하세요"))
						return
					}
					if save() {
						rerunSetup = true
						dialog.Accept()
					}
				}},
				PushButton{Text: "인증키 재생성", OnClicked: ui.regenerateAuthentication},
				PushButton{Text: "P4 provisioning 초기화", OnClicked: ui.resetP4Provisioning},
			}},
			Composite{Layout: HBox{}, Children: []Widget{
				HSpacer{},
				PushButton{AssignTo: &saveButton, Text: "저장", OnClicked: func() {
					if save() {
						dialog.Accept()
					}
				}},
				PushButton{AssignTo: &cancelButton, Text: "취소", OnClicked: func() { dialog.Cancel() }},
			}},
		},
	}
	if _, err := definition.Run(ui.mw); err != nil {
		ui.showError("Settings 오류", err)
		return
	}
	if rerunSetup {
		ui.runSetupWizard()
	}
}

func (ui *nativeUI) regenerateAuthentication() {
	if ui.app.configSnapshot().ReceiveMode == receiveModeFTP {
		ui.showError("인증키 재생성", fmt.Errorf("P4 인증키 재생성은 TCP 수신 방식에서만 사용할 수 있습니다"))
		return
	}
	device := ui.provisionDevice()
	if device == nil {
		ui.showError("인증키 재생성", fmt.Errorf("P4 USB를 연결하고 장치 설정을 다시 실행하세요"))
		return
	}
	go func() {
		original := ui.app.configSnapshot()
		wasRunning := ui.app.snapshot().ServerRunning
		token, err := generateTetherToken()
		if err == nil {
			cfg := original
			cfg.Token = token
			cfg.ProvisioningComplete = false
			ui.app.stopServerAndWait(5 * time.Second)
			err = ui.app.updateConfig(cfg)
			if err == nil {
				err = ui.app.startServer()
			}
			if err == nil {
				ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
				err = ui.app.waitServerListening(ctx)
				if err == nil {
					err = device.SetAuthToken(ctx, token)
				}
				if err == nil {
					err = device.TestReceiver(ctx)
				}
				cancel()
			}
			if err == nil {
				cfg.ProvisioningComplete = true
				err = ui.app.updateConfig(cfg)
			}
		}
		if err != nil {
			ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			if original.Token != "" {
				_ = device.SetAuthToken(ctx, original.Token)
			}
			cancel()
			ui.app.stopServerAndWait(5 * time.Second)
			_ = ui.app.updateConfig(original)
			if wasRunning {
				_ = ui.app.startServer()
			}
		}
		ui.mw.Synchronize(func() {
			if err != nil {
				ui.showError("인증키 재생성 실패", err)
			} else {
				walk.MsgBox(ui.mw, "인증키", "P4와 Receiver 인증키를 갱신했습니다.", walk.MsgBoxIconInformation)
			}
		})
	}()
}

func (ui *nativeUI) resetP4Provisioning() {
	device := ui.provisionDevice()
	if device == nil {
		ui.showError("P4 설정 초기화", fmt.Errorf("P4 USB가 연결되어 있지 않습니다"))
		return
	}
	if walk.MsgBox(ui.mw, "P4 설정 초기화", "P4의 tether_cfg namespace만 초기화합니다. 사진과 수신 이력은 삭제하지 않습니다.", walk.MsgBoxYesNo|walk.MsgBoxIconWarning) != walk.DlgCmdYes {
		return
	}
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		err := device.Reset(ctx)
		cancel()
		if err == nil {
			cfg := ui.app.configSnapshot()
			cfg.ProvisioningComplete = false
			_ = ui.app.updateConfig(cfg)
		}
		ui.mw.Synchronize(func() {
			if err != nil {
				ui.showError("P4 설정 초기화 실패", err)
			} else {
				ui.runSetupWizard()
			}
		})
	}()
}

func (ui *nativeUI) showError(title string, err error) {
	walk.MsgBox(ui.mw, title, err.Error(), walk.MsgBoxIconError)
}

func localServerStatus(status string) string {
	switch status {
	case "Stopped":
		return "중지됨"
	case "Starting…":
		return "시작 중…"
	case "Listening":
		return "수신 대기 중"
	case "Stopping…":
		return "중지 중…"
	default:
		return status
	}
}
