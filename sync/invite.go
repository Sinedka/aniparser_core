package main

import (
	"crypto/rand"
	"errors"
	"os"
	"path/filepath"

	"github.com/pocketbase/pocketbase/core"
	"github.com/pocketbase/pocketbase/tools/security"
)

const invitePrefix = "https://aniparser.site/invite/#"

func migrateInvites(app core.App) error {
	_, err := app.DB().NewQuery("ALTER TABLE friend_links ADD COLUMN sealed TEXT NOT NULL DEFAULT ''").Execute()
	return err
}

// Only the owner can recover a reusable link. Keep its encryption key outside SQLite.
func inviteKey(app core.App, create bool) (string, error) {
	path := filepath.Join(app.DataDir(), "invites.key")
	key, err := os.ReadFile(path)
	if create && errors.Is(err, os.ErrNotExist) {
		key = make([]byte, 32)
		if _, err = rand.Read(key); err != nil {
			return "", err
		}
		file, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
		if err != nil {
			return "", err
		}
		_, err = file.Write(key)
		closeErr := file.Close()
		return string(key), errors.Join(err, closeErr)
	}
	if err != nil {
		return "", err
	}
	if len(key) != 32 {
		return "", errors.New("invalid invite key")
	}
	return string(key), nil
}

func recoverInvite(app core.App, sealed, hash string) string {
	key, err := inviteKey(app, false)
	if err != nil || len(sealed) != 72 {
		return ""
	}
	code, err := security.Decrypt(sealed, key)
	if err != nil || digest(string(code)) != hash {
		return ""
	}
	return invitePrefix + string(code)
}
