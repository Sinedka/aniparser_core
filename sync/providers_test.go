package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/pocketbase/pocketbase/core"
)

func TestIndependentCredentials(t *testing.T) {
	app := core.NewBaseApp(core.BaseAppConfig{DataDir: t.TempDir()})
	if err := app.Bootstrap(); err != nil {
		t.Fatal(err)
	}
	defer app.ResetBootstrapState()
	for _, tc := range []struct {
		name, config             string
		panel, required, wantErr bool
	}{
		{"none", "", false, false, false},
		{"panel only", "", true, false, false},
		{"providers only", "{}", false, true, false},
		{"both", "{}", true, true, false},
		{"missing directory", "", false, true, true},
		{"missing file", "", true, true, true},
		{"invalid optional", "{", true, false, true},
		{"invalid required", "{", false, true, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			dir := ""
			if tc.panel || tc.config != "" {
				dir = t.TempDir()
			}
			t.Setenv("CREDENTIALS_DIRECTORY", dir)
			t.Setenv("ANIPARSER_REQUIRE_PROVIDERS", "0")
			if tc.required {
				t.Setenv("ANIPARSER_REQUIRE_PROVIDERS", "1")
			}
			if tc.panel {
				if err := os.WriteFile(filepath.Join(dir, "panel.key"), []byte("synthetic"), 0600); err != nil {
					t.Fatal(err)
				}
			}
			if tc.config != "" {
				if err := os.WriteFile(filepath.Join(dir, "providers.json"), []byte(tc.config), 0600); err != nil {
					t.Fatal(err)
				}
			}
			if err := configure(app); (err != nil) != tc.wantErr {
				t.Fatalf("configure: %v", err)
			}
		})
	}
}
