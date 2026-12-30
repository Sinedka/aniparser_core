package main

import (
	"bytes"
	"encoding/base64"
	"image"
	"image/jpeg"
	"testing"
)

func TestProfile(t *testing.T) {
	for _, s := range []string{"ab", "too long", "@john", "кто", "alice@example.org"} {
		p := Profile{Username: s, DisplayName: "Тест"}
		if p.normalize() {
			t.Fatal("invalid username accepted")
		}
	}
	var b bytes.Buffer
	jpeg.Encode(&b, image.NewGray(image.Rect(0, 0, 24, 24)), nil)
	p := Profile{Username: "Test_1", DisplayName: " Тест ", Avatar: base64.StdEncoding.EncodeToString(append(b.Bytes(), []byte("private")...))}
	if !p.normalize() || p.Username != "test_1" || p.DisplayName != "Тест" {
		t.Fatal("invalid normalized profile")
	}
	raw, _ := base64.StdEncoding.DecodeString(p.Avatar)
	if bytes.Contains(raw, []byte("private")) {
		t.Fatal("extra data retained")
	}
	p.Avatar = "not an image"
	if p.normalize() {
		t.Fatal("invalid photo accepted")
	}
}
