package main

import "github.com/pocketbase/pocketbase/core"

// Retained for databases upgrading across the original invite migration.
func migrateInvites(app core.App) error {
	_, err := app.DB().NewQuery("ALTER TABLE friend_links ADD COLUMN sealed TEXT NOT NULL DEFAULT ''").Execute()
	return err
}
