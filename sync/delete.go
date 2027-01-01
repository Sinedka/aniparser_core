package main

import (
	"context"
	"golang.org/x/oauth2"
	"strings"
	"time"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

// Always delete through PocketBase so relations and external authentication
// records are handled by its record hooks. The caller owns the transaction.
func eraseAccount(tx core.App, user *core.Record) error {
	for _, sql := range []string{
		"DELETE FROM anime_votes WHERE voter={:u} OR list IN (SELECT id FROM anime_lists WHERE owner={:u})",
		"DELETE FROM anime_lists WHERE owner={:u}",
		"DELETE FROM profile_hearts WHERE owner={:u} OR viewer={:u}",
		"DELETE FROM profile_visibility WHERE owner={:u}",
		"DELETE FROM profile_presence WHERE device IN (SELECT id FROM devices WHERE owner={:u})",
		"DELETE FROM suggestions WHERE relation IN (SELECT id FROM friendships WHERE inviter={:u} OR applicant={:u})",
		"DELETE FROM friendships WHERE inviter={:u} OR applicant={:u}",
		"DELETE FROM friend_links WHERE owner={:u}",
	} {
		if _, err := tx.DB().NewQuery(sql).Bind(dbx.Params{"u": user.Id}).Execute(); err != nil {
			return err
		}
	}
	for _, table := range []string{"devices", "entries", "receipts", "sync_streams", "user_profiles", "blocked_accounts"} {
		if _, err := tx.DB().NewQuery("DELETE FROM " + table + " WHERE owner={:u}").Bind(dbx.Params{"u": user.Id}).Execute(); err != nil {
			return err
		}
	}
	return tx.Delete(user)
}

type deletionProof struct {
	Email    string `json:"email"`
	Password string `json:"password"`
	Provider string `json:"provider"`
	Code     string `json:"code"`
	Verifier string `json:"codeVerifier"`
}

// Exchange the code directly without logging in, linking or creating a user.
func (in deletionProof) externalID(e *core.RequestEvent) (string, error) {
	c := e.Auth.Collection()
	cfg, ok := c.OAuth2.GetProviderConfig(in.Provider)
	if !ok || !c.OAuth2.Enabled || (in.Provider != "google" && in.Provider != "github") || len(in.Verifier) < 43 || len(in.Verifier) > 128 || in.Code == "" || len(in.Code) > 4096 {
		return "", e.BadRequestError("Invalid provider confirmation", nil)
	}
	p, err := cfg.InitProvider()
	if err != nil || !p.PKCE() {
		return "", e.ForbiddenError("Provider unavailable", nil)
	}
	ctx, cancel := context.WithTimeout(e.Request.Context(), 10*time.Second)
	defer cancel()
	p.SetContext(ctx)
	p.SetRedirectURL(strings.TrimSuffix(e.App.Settings().Meta.AppURL, "/") + "/oauth/callback")
	token, err := p.FetchToken(in.Code, oauth2.VerifierOption(in.Verifier))
	if err != nil {
		return "", e.ForbiddenError("Authorization failed", nil)
	}
	identity, err := p.FetchAuthUser(token)
	if err != nil || identity.Id == "" || !strings.EqualFold(identity.Email, e.Auth.Email()) {
		return "", e.ForbiddenError("Identity mismatch", nil)
	}
	return identity.Id, nil
}

func deleteAccount(e *core.RequestEvent) error {
	var in deletionProof
	if e.BindBody(&in) != nil || in.Email == "" || !strings.EqualFold(in.Email, e.Auth.Email()) {
		return e.BadRequestError("Confirmation required", nil)
	}
	var providerID string
	if in.Provider != "" {
		id, err := in.externalID(e)
		if err != nil {
			return err
		}
		providerID = id
	} else if len(in.Password) < 8 || len(in.Password) > 72 || !e.Auth.ValidatePassword(in.Password) {
		return e.ForbiddenError("Invalid confirmation", nil)
	}
	err := e.App.RunInTransaction(func(tx core.App) error {
		// Lock the device row and recheck the credentials before committing.
		res, err := tx.DB().NewQuery("UPDATE devices SET seen=unixepoch() WHERE owner={:u} AND secret={:s} AND expires>unixepoch()").Bind(dbx.Params{"u": e.Auth.Id, "s": digest(e.Request.Header.Get("X-Session"))}).Execute()
		if err != nil {
			return err
		}
		if n, _ := res.RowsAffected(); n != 1 {
			return e.UnauthorizedError("Session expired", nil)
		}
		user, err := tx.FindRecordById("users", e.Auth.Id)
		if err != nil {
			return err
		}
		if user.TokenKey() != e.Auth.TokenKey() || user.Email() != e.Auth.Email() {
			return e.ForbiddenError("Sign in again", nil)
		}
		if providerID != "" {
			rel, err := tx.FindFirstExternalAuthByExpr(dbx.HashExp{"collectionRef": user.Collection().Id, "provider": in.Provider, "providerId": providerID, "recordRef": user.Id})
			if err != nil || rel == nil {
				return e.ForbiddenError("Provider not linked", nil)
			}
		}
		return eraseAccount(tx, user)
	})
	if err != nil {
		return err
	}
	return e.JSON(200, map[string]bool{"deleted": true})
}
