package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
)

func main() {
	appDir := determineAppDir()
	defaultOutput := filepath.Join(appDir, "received")
	defaultHistory := filepath.Join(appDir, "receiver_history.jsonl")
	defaultConfigPath := filepath.Join(appDir, "receiver_config.json")

	gui := flag.Bool("gui", false, "Windows 로컬 UI 실행")
	webUI := flag.Bool("web-ui", false, "호환용 로컬 웹 UI 실행")
	noBrowser := flag.Bool("no-browser", false, "웹 UI 브라우저 자동 실행 안 함")
	webAddress := flag.String("web-address", "127.0.0.1:0", "로컬 웹 UI 주소")
	bind := flag.String("bind", "0.0.0.0", "TCP 수신 바인드 주소")
	port := flag.Int("port", 5001, "TCP 수신 포트")
	output := flag.String("output", defaultOutput, "수신 파일 저장 폴더")
	token := flag.String("token", "", "펌웨어와 동일한 인증 토큰")
	history := flag.String("history", defaultHistory, "중복 수신 방지 이력 파일")
	legacyDB := flag.String("db", "", "--history의 호환 별칭")
	configPath := flag.String("config", defaultConfigPath, "GUI 설정 파일")
	flag.Parse()
	if *legacyDB != "" {
		*history = *legacyDB
	}

	runGUI := *gui || (len(os.Args) == 1 && !*webUI)
	if runGUI {
		app, err := newReceiverApp(appDir, *configPath, *history)
		if err != nil {
			fmt.Fprintln(os.Stderr, "ERROR", err)
			os.Exit(1)
		}
		if err := app.runNativeUI(); err != nil {
			fmt.Fprintln(os.Stderr, "ERROR", err)
			os.Exit(1)
		}
		return
	}

	if *webUI {
		address, err := parseWebAddress(*webAddress)
		if err != nil {
			fmt.Fprintln(os.Stderr, "ERROR", err)
			os.Exit(2)
		}
		app, err := newReceiverApp(appDir, *configPath, *history)
		if err != nil {
			fmt.Fprintln(os.Stderr, "ERROR", err)
			os.Exit(1)
		}
		if err := app.runWebUI(address, !*noBrowser); err != nil {
			fmt.Fprintln(os.Stderr, "ERROR", err)
			os.Exit(1)
		}
		return
	}

	if *token == "" || *token == "change-me" {
		fmt.Fprintln(os.Stderr, "ERROR --token must be provided and must not be change-me")
		os.Exit(2)
	}
	if *port < 1 || *port > 65535 {
		fmt.Fprintln(os.Stderr, "ERROR --port must be between 1 and 65535")
		os.Exit(2)
	}
	journal, err := openJournal(*history)
	if err != nil {
		fmt.Fprintln(os.Stderr, "ERROR", err)
		os.Exit(1)
	}
	server := &ReceiverServer{
		Bind:    *bind,
		Port:    *port,
		Output:  *output,
		Token:   *token,
		Journal: journal,
		Report:  func(message string) { fmt.Println(message) },
	}
	if err := server.Run(context.Background()); err != nil {
		os.Exit(1)
	}
}
