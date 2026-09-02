package main

import (
	"bytes"
	"strings"
	"testing"
)

func TestGenerateTetherTokenEncodes256BitsWithoutExposingBinary(t *testing.T) {
	source := bytes.NewReader(bytes.Repeat([]byte{0xab}, 32))
	token, err := generateTetherTokenFrom(source)
	if err != nil {
		t.Fatal(err)
	}
	if len(token) != 64 || token != strings.Repeat("ab", 32) {
		t.Fatalf("token = %q", token)
	}
}
