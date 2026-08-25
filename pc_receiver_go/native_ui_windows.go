//go:build windows

package main

import (
	"fmt"
	"runtime"
	"strings"
	"sync/atomic"
	"time"

	"github.com/lxn/walk"
	. "github.com/lxn/walk/declarative"
)

type nativeUI struct {
	app *ReceiverApp
	mw  *walk.MainWindow

	bindEdit       *walk.LineEdit
	portEdit       *walk.LineEdit
	outputEdit     *walk.LineEdit
	tokenEdit      *walk.LineEdit
	remoteHostEdit *walk.LineEdit
	remotePortEdit *walk.LineEdit
	remoteKeyEdit  *walk.LineEdit
	senderIDEdit   *walk.LineEdit
	repeatEdit     *walk.LineEdit
	timeoutEdit    *walk.LineEdit
	configPortEdit *walk.LineEdit

	serverStatus  *walk.Label
	remoteStatus  *walk.Label
	preview       *walk.ImageView
	previewLabel  *walk.Label
	logEdit       *walk.TextEdit
	startButton   *walk.PushButton
	stopButton    *walk.PushButton
	remoteButtons []*walk.PushButton

	previewImage   walk.Image
	previewVersion int64
	logCount       int
	closing        atomic.Bool
}

func (app *ReceiverApp) runNativeUI() error {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()

	ui := &nativeUI{app: app}
	cfg := app.snapshot().Config
	var windowIcon Property
	if icon, err := walk.NewIconFromResourceId(2); err == nil {
		windowIcon = icon
	}

	window := MainWindow{
		AssignTo: &ui.mw,
		Title:    "Canon Tether Receiver Go",
		Icon:     windowIcon,
		Size:     Size{Width: 1280, Height: 820},
		MinSize:  Size{Width: 960, Height: 640},
		Layout:   VBox{Margins: Margins{Left: 10, Top: 10, Right: 10, Bottom: 10}},
		Children: []Widget{
			HSplitter{HandleWidth: 6, Children: []Widget{
				Composite{StretchFactor: 3, Layout: VBox{}, Children: []Widget{
					Label{AssignTo: &ui.previewLabel, Text: "이미지 수신 대기 중"},
					ImageView{AssignTo: &ui.preview, StretchFactor: 1, Mode: ImageViewModeShrink},
				}},
				Composite{StretchFactor: 2, MinSize: Size{Width: 390}, Layout: VBox{}, Children: []Widget{
					GroupBox{Title: "테더링 수신", MinSize: Size{Height: 190}, Layout: Grid{Columns: 3}, Children: []Widget{
						Label{Text: "바인드 주소"}, LineEdit{AssignTo: &ui.bindEdit, Text: cfg.Bind, ColumnSpan: 2},
						Label{Text: "TCP 포트"}, LineEdit{AssignTo: &ui.portEdit, Text: string(cfg.Port), ColumnSpan: 2},
						Label{Text: "저장 폴더"}, LineEdit{AssignTo: &ui.outputEdit, Text: cfg.Output}, PushButton{Text: "찾아보기", OnClicked: ui.browseOutput},
						Label{Text: "인증 토큰"}, LineEdit{AssignTo: &ui.tokenEdit, Text: cfg.Token, PasswordMode: true, ColumnSpan: 2},
						Composite{ColumnSpan: 3, Layout: HBox{MarginsZero: true}, Children: []Widget{
							PushButton{AssignTo: &ui.startButton, Text: "수신 시작", OnClicked: ui.startServer},
							PushButton{AssignTo: &ui.stopButton, Text: "수신 중지", OnClicked: ui.stopServer},
							PushButton{Text: "설정 저장", OnClicked: ui.saveConfig},
						}},
						Label{Text: "상태"}, Label{AssignTo: &ui.serverStatus, Text: "Stopped", ColumnSpan: 2},
					}},
					GroupBox{Title: "P4 원격 제어 / S3", MinSize: Size{Height: 250}, Layout: Grid{Columns: 4}, Children: []Widget{
						Label{Text: "P4 주소"}, LineEdit{AssignTo: &ui.remoteHostEdit, Text: cfg.P4Remote.Host},
						Label{Text: "UDP 포트"}, LineEdit{AssignTo: &ui.remotePortEdit, Text: string(cfg.P4Remote.Port)},
						Label{Text: "HMAC 키"}, LineEdit{AssignTo: &ui.remoteKeyEdit, Text: cfg.P4Remote.Key, PasswordMode: true, ColumnSpan: 3},
						Label{Text: "Sender ID"}, LineEdit{AssignTo: &ui.senderIDEdit, Text: string(cfg.S3Sender.SenderID)},
						Label{Text: "반복"}, LineEdit{AssignTo: &ui.repeatEdit, Text: string(cfg.S3Sender.Repeat)},
						Label{Text: "Timeout"}, LineEdit{AssignTo: &ui.timeoutEdit, Text: string(cfg.S3Sender.Timeout)},
						Label{Text: "S3 설정 포트"}, LineEdit{AssignTo: &ui.configPortEdit, Text: string(cfg.S3Sender.ConfigPort)},
						Composite{ColumnSpan: 4, Layout: HBox{MarginsZero: true}, Children: []Widget{
							PushButton{Text: "조리개 −", OnClicked: func() { ui.sendRemote("aperture-down") }},
							PushButton{Text: "조리개 +", OnClicked: func() { ui.sendRemote("aperture-up") }},
							PushButton{Text: "촬영", OnClicked: func() { ui.sendRemote("shoot") }},
							PushButton{Text: "S3 설정", OnClicked: ui.provisionS3},
						}},
						Label{Text: "원격 상태"}, Label{AssignTo: &ui.remoteStatus, Text: "Remote ready", ColumnSpan: 3},
					}},
					GroupBox{Title: "작업 로그", MinSize: Size{Height: 180}, StretchFactor: 1, Layout: VBox{}, Children: []Widget{
						TextEdit{AssignTo: &ui.logEdit, ReadOnly: true, VScroll: true, StretchFactor: 1},
					}},
				}},
			}},
		},
	}
	if err := window.Create(); err != nil {
		return err
	}
	ui.remoteButtons = []*walk.PushButton{}
	ui.refresh()

	done := make(chan struct{})
	ui.mw.Closing().Attach(func(canceled *bool, reason walk.CloseReason) {
		if ui.closing.Swap(true) {
			return
		}
		close(done)
		app.beginShutdown()
		app.stopServerAndWait(5 * time.Second)
		if ui.previewImage != nil {
			ui.previewImage.Dispose()
			ui.previewImage = nil
		}
	})

	go ui.poll(done)
	go func() {
		time.Sleep(400 * time.Millisecond)
		if ui.closing.Load() || app.isShuttingDown() {
			return
		}
		if err := app.startServer(); err == nil {
			time.Sleep(800 * time.Millisecond)
			if !ui.closing.Load() && !app.isShuttingDown() {
				_ = app.runS3Provision(true)
			}
		}
	}()

	ui.mw.Run()
	return nil
}

func (ui *nativeUI) configFromFields() Config {
	return Config{
		Bind:   strings.TrimSpace(ui.bindEdit.Text()),
		Port:   TextValue(strings.TrimSpace(ui.portEdit.Text())),
		Output: strings.TrimSpace(ui.outputEdit.Text()),
		Token:  ui.tokenEdit.Text(),
		P4Remote: RemoteConfig{
			Host: strings.TrimSpace(ui.remoteHostEdit.Text()),
			Port: TextValue(strings.TrimSpace(ui.remotePortEdit.Text())),
			Key:  ui.remoteKeyEdit.Text(),
		},
		S3Sender: SenderConfig{
			SenderID:   TextValue(strings.TrimSpace(ui.senderIDEdit.Text())),
			Repeat:     TextValue(strings.TrimSpace(ui.repeatEdit.Text())),
			Timeout:    TextValue(strings.TrimSpace(ui.timeoutEdit.Text())),
			ConfigPort: TextValue(strings.TrimSpace(ui.configPortEdit.Text())),
		},
	}
}

func (ui *nativeUI) persistFields() bool {
	if err := ui.app.updateConfig(ui.configFromFields()); err != nil {
		ui.showError("설정 오류", err)
		return false
	}
	return true
}

func (ui *nativeUI) saveConfig() {
	if ui.persistFields() {
		walk.MsgBox(ui.mw, "설정 저장", "설정을 저장했습니다.", walk.MsgBoxIconInformation)
	}
}

func (ui *nativeUI) startServer() {
	if !ui.persistFields() {
		return
	}
	if err := ui.app.startServer(); err != nil {
		ui.showError("수신 시작 실패", err)
	}
}

func (ui *nativeUI) stopServer() {
	ui.app.stopServer()
}

func (ui *nativeUI) browseOutput() {
	dialog := new(walk.FileDialog)
	dialog.Title = "수신 파일 저장 폴더 선택"
	dialog.InitialDirPath = ui.outputEdit.Text()
	accepted, err := dialog.ShowBrowseFolder(ui.mw)
	if err != nil {
		ui.showError("폴더 선택 실패", err)
		return
	}
	if accepted {
		ui.outputEdit.SetText(dialog.FilePath)
	}
}

func (ui *nativeUI) sendRemote(command string) {
	if !ui.persistFields() {
		return
	}
	if err := ui.app.runRemote(command); err != nil {
		ui.showError("원격 명령 실패", err)
	}
}

func (ui *nativeUI) provisionS3() {
	if !ui.persistFields() {
		return
	}
	if err := ui.app.runS3Provision(false); err != nil {
		ui.showError("S3 설정 실패", err)
	}
}

func (ui *nativeUI) showError(title string, err error) {
	walk.MsgBox(ui.mw, title, err.Error(), walk.MsgBoxIconError)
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
	snapshot := ui.app.snapshot()
	ui.serverStatus.SetText(localServerStatus(snapshot.ServerStatus))
	ui.remoteStatus.SetText(snapshot.RemoteStatus)
	ui.startButton.SetEnabled(!snapshot.ServerRunning)
	ui.stopButton.SetEnabled(snapshot.ServerRunning)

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
		lines := make([]string, 0, len(snapshot.Logs))
		for _, item := range snapshot.Logs {
			lines = append(lines, fmt.Sprintf("[%s] %s", item.Time, item.Message))
		}
		text := strings.Join(lines, "\r\n")
		ui.logEdit.SetText(text)
		ui.logEdit.SetTextSelection(len(text), len(text))
		ui.logCount = len(snapshot.Logs)
	}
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
