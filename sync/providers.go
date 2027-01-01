package main

import (
	"encoding/json"
	"errors"
	"net"
	"net/url"
	"os"
	"strings"

	"github.com/pocketbase/pocketbase/core"
	"github.com/pocketbase/pocketbase/tools/security"
	"golang.org/x/oauth2"
)

// Only the server reads the provisioned systemd credential. Omitted sections
// preserve settings supplied through the local PocketBase dashboard.
type settings struct {
	Origin string                       `json:"origin"`
	SMTP   *core.SMTPConfig             `json:"smtp"`
	Sender string                       `json:"sender"`
	OAuth  *[]core.OAuth2ProviderConfig `json:"oauth"`
}

func configure(app core.App) error {
	dir := os.Getenv("CREDENTIALS_DIRECTORY")
	required := os.Getenv("ANIPARSER_REQUIRE_PROVIDERS") == "1"
	if dir == "" {
		if required {
			return errors.New("missing provider credential directory")
		}
		return nil
	}
	b, err := os.ReadFile(dir + "/providers.json")
	// Other systemd credentials (e.g. panel.key) also create this directory.
	if errors.Is(err, os.ErrNotExist) && !required {
		return nil
	}
	if err != nil {
		return err
	}
	var s settings
	if json.Unmarshal(b, &s) != nil {
		return errors.New("invalid provider settings")
	}
	return app.RunInTransaction(func(tx core.App) error {
		config := tx.Settings()
		if s.Origin != "" {
			u, err := url.Parse(s.Origin)
			if err != nil || u.Scheme != "https" || u.Hostname() == "" || u.User != nil || u.Path != "" || u.RawQuery != "" || u.Fragment != "" {
				return errors.New("invalid public origin")
			}
			config.Meta.AppURL = s.Origin
		}
		if s.SMTP != nil {
			config.SMTP = *s.SMTP
			config.Meta.SenderName = "AniParser"
			config.Meta.SenderAddress = s.Sender
		}
		if err := tx.Save(config); err != nil {
			return errors.New("invalid SMTP or public URL settings")
		}
		if s.OAuth != nil {
			c, err := tx.FindCollectionByNameOrId("users")
			if err != nil {
				return err
			}
			for _, p := range *s.OAuth {
				if p.Name != "google" && p.Name != "github" {
					return errors.New("unsupported provider")
				}
				if p.Name == "google" {
					u, _ := url.Parse(config.Meta.AppURL)
					if net.ParseIP(u.Hostname()) != nil {
						return errors.New("Google requires a domain")
					}
				}
			}
			c.OAuth2.Providers = *s.OAuth
			c.OAuth2.Enabled = len(*s.OAuth) > 0
			if tx.Save(c) != nil {
				return errors.New("invalid OAuth settings")
			}
		}
		return nil
	})
}
func providers(e *core.RequestEvent) error {
	c, err := e.App.FindCachedCollectionByNameOrId("users")
	if err != nil {
		return err
	}
	var body struct {
		Provider string `json:"provider"`
	}
	if e.BindBody(&body) != nil {
		return e.BadRequestError("Invalid provider", nil)
	}
	available := []string{}
	if c.OAuth2.Enabled {
		for _, config := range c.OAuth2.Providers {
			if config.Name != "google" && config.Name != "github" {
				continue
			}
			p, err := config.InitProvider()
			if err != nil || !p.PKCE() {
				continue
			}
			available = append(available, config.Name)
			if body.Provider == config.Name {
				redirect := strings.TrimSuffix(e.App.Settings().Meta.AppURL, "/") + "/oauth/callback"
				p.SetRedirectURL(redirect)
				state := security.RandomString(40)
				verifier := security.RandomString(64)
				target := p.BuildAuthURL(state, oauth2.S256ChallengeOption(verifier))
				return e.JSON(200, map[string]string{"url": target, "state": state, "codeVerifier": verifier, "provider": config.Name, "redirectURL": redirect})
			}
		}
	}
	if body.Provider != "" {
		return e.Error(501, "Provider disabled", nil)
	}
	return e.JSON(200, map[string]any{"providers": available, "smtp": e.App.Settings().SMTP.Enabled})
}
