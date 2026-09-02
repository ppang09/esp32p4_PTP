//go:build !windows

package main

import "errors"

func (app *ReceiverApp) runNativeUI() error {
	return errors.New("로컬 UI는 Windows에서만 지원됩니다. --web-ui를 사용하세요")
}
