package main

import (
	"bytes"
	"encoding/base64"
	"image"
	"image/jpeg"
	"strings"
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

func TestProfileBio(t *testing.T) {
	p := Profile{Username: "viewer", DisplayName: "Зритель", Bio: "  Первая\r\nВторая 🌙  "}
	if !p.normalize() || p.Bio != "Первая\nВторая 🌙" {
		t.Fatal("bio normalization")
	}
	p.Bio = strings.Repeat("Я", 300)
	if !p.normalize() {
		t.Fatal("300 characters must fit")
	}
	for _, invalid := range []string{p.Bio + "я", "a\x00b", "a\u202eb"} {
		p.Bio = invalid
		if p.normalize() {
			t.Fatal("invalid bio accepted")
		}
	}
}

func TestAvatarPreview(t *testing.T) {
	img := image.NewGray(image.Rect(0, 0, 512, 512))
	for i := range img.Pix {
		img.Pix[i] = byte(i * i / 47)
	}
	var b bytes.Buffer
	jpeg.Encode(&b, img, nil)
	raw := base64.StdEncoding.EncodeToString(b.Bytes())
	small := avatarPreview(raw)
	preview, err := base64.StdEncoding.DecodeString(small)
	if err != nil {
		t.Fatal(err)
	}
	size, err := jpeg.DecodeConfig(bytes.NewReader(preview))
	if err != nil || size.Width != 80 || size.Height != 80 || len(small) >= len(raw) {
		t.Fatal("invalid preview")
	}
}
