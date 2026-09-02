package main

import (
	"crypto/rand"
	"encoding/hex"
	"io"
)

func generateTetherTokenFrom(source io.Reader) (string, error) {
	var secret [32]byte
	if _, err := io.ReadFull(source, secret[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(secret[:]), nil
}

func generateTetherToken() (string, error) {
	return generateTetherTokenFrom(rand.Reader)
}
