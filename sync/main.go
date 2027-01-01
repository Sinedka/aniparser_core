package main

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase"
	"github.com/pocketbase/pocketbase/apis"
	"github.com/pocketbase/pocketbase/core"
)

type Op struct {
	ID    string          `json:"id"`
	Key   string          `json:"key"`
	Base  int64           `json:"base"`
	Value json.RawMessage `json:"value"`
}
type Batch struct {
	Epoch           string `json:"epoch"`
	Stream          string `json:"stream"`
	Sequence        int64  `json:"sequence"`
	AlertCursor     *int64 `json:"alert_cursor"`
	ProfileRevision int64  `json:"profile_revision"`
	Cursor          int64  `json:"cursor"`
	Ops             []Op   `json:"ops"`
	Revoke          string `json:"revoke"`
}
type Row struct {
	Key  string `db:"k" json:"key"`
	Rev  int64  `db:"rev" json:"rev"`
	Data string `db:"data" json:"data"`
}
type Device struct {
	ID      string `db:"id" json:"id"`
	Name    string `db:"name" json:"name"`
	Seen    int64  `db:"seen" json:"seen"`
	Current bool   `db:"current" json:"current"`
}

func digest(s string) string { return fmt.Sprintf("%x", sha256.Sum256([]byte(s))) }

func migrate(app core.App) error {
	c, err := app.FindCollectionByNameOrId("users")
	if err != nil {
		return err
	}
	allow := ""
	c.CreateRule = &allow
	c.ListRule = nil
	c.ViewRule = nil
	c.UpdateRule = nil
	c.DeleteRule = nil
	c.AuthToken.Duration = 90 * 86400
	c.AuthAlert.Enabled = false
	if err = app.Save(c); err != nil {
		return err
	}
	for _, sql := range []string{
		"CREATE TABLE devices(id TEXT PRIMARY KEY, owner TEXT NOT NULL, secret TEXT UNIQUE, name TEXT, seen INTEGER, expires INTEGER)",
		"CREATE TABLE entries(rev INTEGER PRIMARY KEY AUTOINCREMENT,owner TEXT NOT NULL,k TEXT NOT NULL,data TEXT NOT NULL,UNIQUE(owner,k))",
		"CREATE INDEX pull ON entries(owner,rev)",
		"CREATE TABLE receipts(owner TEXT,op TEXT,PRIMARY KEY(owner,op)) WITHOUT ROWID",
	} {
		if _, err = app.DB().NewQuery(sql).Execute(); err != nil {
			return err
		}
	}
	app.Settings().TrustedProxy.Headers = []string{"X-Real-IP"}
	app.Settings().RateLimits.Enabled = true
	app.Settings().Meta.AppURL = "https://164.92.150.21:9443"
	return app.Save(app.Settings())
}
func login(e *core.RecordAuthRequestEvent) error {
	if !strings.HasSuffix(e.Request.URL.Path, "/auth-with-password") && !strings.HasSuffix(e.Request.URL.Path, "/auth-with-oauth2") {
		return e.Next()
	}
	name := e.Request.Header.Get("X-Device")
	if name != "Android" && name != "Linux" && name != "Windows" {
		name = "AniParser"
	}
	secret := rand.Text()
	now := time.Now().Unix()
	res, err := e.App.DB().NewQuery("INSERT INTO devices SELECT {:id},{:u},{:s},{:n},{:t},{:x} WHERE EXISTS (SELECT 1 FROM users WHERE id={:u}) AND NOT EXISTS (SELECT 1 FROM blocked_accounts WHERE owner={:u})").Bind(dbx.Params{"id": rand.Text(), "u": e.Record.Id, "s": digest(secret), "n": name, "t": now, "x": now + 90*86400}).Execute()
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n != 1 {
		return e.ForbiddenError("Account disabled", nil)
	}
	e.Meta = map[string]string{"session": secret}
	return e.Next()
}

var keyPattern = regexp.MustCompile(`^([hfspe]:[1-9][0-9]{0,18}|a:(autoNext|opening|speed|seekSeconds|quality))$`)
var idPattern = regexp.MustCompile(`^[a-f0-9]{32}$`)

type Progress struct {
	ID      int64  `json:"anime_id"`
	Time    int64  `json:"time"`
	Episode string `json:"episode"`
	Player  string `json:"player"`
	Dubber  string `json:"dubber"`
}

func valid(o Op) bool {
	if !idPattern.MatchString(o.ID) || !keyPattern.MatchString(o.Key) || o.Base < 0 || len(o.Value) == 0 || len(o.Value) > 32768 {
		return false
	}
	k, v := o.Key[2:], string(o.Value)
	if o.Key[0] != 'a' {
		if _, err := strconv.ParseInt(k, 10, 64); err != nil {
			return false
		}
	}
	if v == "null" {
		return o.Key[0] != 'a' || k == "quality"
	}
	switch o.Key[0] {
	case 'e':
		var rule map[string]string
		if json.Unmarshal(o.Value, &rule) != nil || !idPattern.MatchString(rule["generation"]) {
			return false
		}
		for _, name := range []string{"title", "player", "dub"} {
			if len(rule[name]) > 4096 {
				return false
			}
		}
		return rule["title"] != "" && (len(rule) == 2 || (len(rule) == 4 && rule["player"] != "" && rule["dub"] != ""))
	case 'h', 'f':
		return v == "true"
	case 's':
		return v == "0" || v == "1" || v == "2" || v == "3"
	case 'p':
		var p Progress
		var fields map[string]any
		if json.Unmarshal(o.Value, &p) != nil || json.Unmarshal(o.Value, &fields) != nil || len(fields) != 5 {
			return false
		}
		_, ok := fields["episode"].(string)
		return ok && fields["time"] != nil && p.Time >= 0 && fmt.Sprint(p.ID) == k && p.Player != "" && p.Dubber != ""
	}
	var x any
	if json.Unmarshal(o.Value, &x) != nil {
		return false
	}
	switch k {
	case "quality":
		s, ok := x.(string)
		return ok && len(s) > 0 && len(s) <= 64
	case "speed":
		return x == 0.5 || x == 0.75 || x == 1.0 || x == 1.25 || x == 1.5 || x == 2.0
	case "seekSeconds":
		return x == 5.0 || x == 10.0 || x == 15.0 || x == 30.0
	case "autoNext":
		return x == true || x == false
	case "opening":
		return x == "manual" || x == "automatic" || x == "disabled"
	}
	return false
}
func wins(o Op, r Row) bool {
	if r.Rev == o.Base {
		return true
	}
	if r.Rev < o.Base || r.Data == "null" {
		return false
	}
	if o.Key[0] == 'h' && string(o.Value) == "true" {
		return true
	}
	if o.Key[0] != 'p' || string(o.Value) == "null" {
		return false
	}
	var before, after Progress
	if json.Unmarshal([]byte(r.Data), &before) != nil || json.Unmarshal(o.Value, &after) != nil {
		return false
	}
	return laterProgress(before, after)
}
func apply(app core.App, u string, o Op, replay bool) (Row, error) {
	p := dbx.Params{"u": u, "k": o.Key, "id": o.ID, "v": string(o.Value)}
	var rows []Row
	err := app.DB().NewQuery("SELECT k,rev,data FROM entries WHERE owner={:u} AND k={:k}").Bind(p).All(&rows)
	if err != nil {
		return Row{}, err
	}
	var r Row
	if len(rows) > 0 {
		r = rows[0]
	}
	// A v1 operation committed just before upgrade may still be in flight.
	var legacy int
	if !replay {
		if err := app.DB().NewQuery("SELECT EXISTS(SELECT 1 FROM receipts WHERE owner={:u} AND op={:id})").Bind(p).Row(&legacy); err != nil {
			return r, err
		}
	}
	if !replay && legacy == 0 && wins(o, r) {
		result, err := app.DB().NewQuery("INSERT OR REPLACE INTO entries(owner,k,data) VALUES({:u},{:k},{:v})").Bind(p).Execute()
		if err != nil {
			return r, err
		}
		rev, err := result.LastInsertId()
		return Row{o.Key, rev, string(o.Value)}, err
	}
	if r.Rev == 0 {
		return r, errors.New("invalid base or duplicate key")
	}
	return r, nil
}
func exchange(e *core.RequestEvent) error {
	var b Batch
	if e.BindBody(&b) != nil || len(b.Ops) > 64 || b.Cursor < 0 || (b.AlertCursor != nil && *b.AlertCursor < 0) {
		return e.BadRequestError("Invalid batch", nil)
	}
	for _, o := range b.Ops {
		if !valid(o) || (o.Key[0] == 'e' && b.AlertCursor == nil) {
			return e.BadRequestError("Invalid operation", nil)
		}
	}
	u := e.Auth.Id
	ack := []Row{}
	changes := []Row{}
	alerts := []Row{}
	devices := []Device{}
	var profile *Profile
	var requests, unread int
	var epoch string
	var reset bool
	denied := errors.New("expired session")
	err := e.App.RunInTransaction(func(tx core.App) error {
		p := dbx.Params{"u": u, "s": digest(e.Request.Header.Get("X-Session")), "t": time.Now().Unix(), "c": b.Cursor, "id": b.Revoke}
		res, err := tx.DB().NewQuery("UPDATE devices SET seen={:t} WHERE owner={:u} AND secret={:s} AND expires>{:t}").Bind(p).Execute()
		if err != nil {
			return err
		}
		if n, _ := res.RowsAffected(); n != 1 {
			return denied
		}
		if b.Revoke != "" {
			if _, err = tx.DB().NewQuery("DELETE FROM devices WHERE owner={:u} AND (id={:id} OR ({:id}='self' AND secret={:s}))").Bind(p).Execute(); err != nil {
				return err
			}
		}
		if err = tx.DB().NewQuery("SELECT epoch FROM sync_generation WHERE singleton=1").Row(&epoch); err != nil {
			return err
		}
		if b.Epoch != epoch {
			reset = true
			b.Ops = nil
			b.Cursor = 0
			p["c"] = int64(0)
			b.AlertCursor = new(int64)
			b.ProfileRevision = -1
		}
		replay, err := checkpoint(tx, u, b)
		if err != nil {
			return err
		}
		for _, o := range b.Ops {
			r, err := apply(tx, u, o, replay)
			if err != nil {
				return err
			}
			ack = append(ack, r)
		}
		if err = tx.DB().NewQuery("SELECT k,rev,data FROM entries WHERE owner={:u} AND k NOT LIKE 'e:%' AND rev>{:c} ORDER BY rev LIMIT 128").Bind(p).All(&changes); err != nil {
			return err
		}
		if b.AlertCursor != nil {
			p["ac"] = *b.AlertCursor
			if err = tx.DB().NewQuery("SELECT k,rev,data FROM entries WHERE owner={:u} AND k LIKE 'e:%' AND rev>{:ac} ORDER BY rev LIMIT 128").Bind(p).All(&alerts); err != nil {
				return err
			}
		}
		if err = unreadCount(tx, u, &unread); err != nil {
			return err
		}
		if err = tx.DB().NewQuery("SELECT count(*) FROM friendships WHERE inviter={:u} AND accepted=0").Bind(p).Row(&requests); err != nil {
			return err
		}
		var rev int64
		if err = tx.DB().NewQuery("SELECT coalesce(max(revision),0) FROM user_profiles WHERE owner={:u}").Bind(p).Row(&rev); err != nil {
			return err
		}
		if rev != b.ProfileRevision && rev != 0 {
			v, err := readProfile(tx, u)
			if err != nil {
				return err
			}
			profile = &v
		}
		return tx.DB().NewQuery("SELECT id,name,seen,secret={:s} AS current FROM devices WHERE owner={:u} AND expires>{:t} ORDER BY seen DESC").Bind(p).All(&devices)
	})
	if errors.Is(err, errSequence) {
		return e.Error(409, "Unexpected sync sequence", nil)
	}
	if err == denied {
		return e.UnauthorizedError("Session expired", nil)
	}
	if err != nil {
		return err
	}
	return e.JSON(200, map[string]any{"epoch": epoch, "reset": reset, "unread_notifications": unread, "friend_requests": requests, "profile": profile, "ack": ack, "changes": changes, "alert_changes": alerts, "devices": devices, "verified": e.Auth.Verified(), "smtp": e.App.Settings().SMTP.Enabled})
}
func main() {
	core.AppMigrations.Register(migrate, nil, "1798600000_sync_v1.go")
	core.AppMigrations.Register(migrateProfiles, nil, "1798600001_profiles.go")
	core.AppMigrations.Register(migratePanel, nil, "1798600002_panel.go")
	core.AppMigrations.Register(migrateFriends, nil, "1798600003_friends.go")
	core.AppMigrations.Register(migrateNotifications, nil, "1798600004_notifications.go")
	core.AppMigrations.Register(migrateInvites, nil, "1798600005_reusable_invites.go")
	core.AppMigrations.Register(migratePush, nil, "1798600006_push.go")
	core.AppMigrations.Register(migrateSocial, nil, "1798600007_social.go")
	core.AppMigrations.Register(migrateBio, nil, "1798600008_profile_bio.go")
	core.AppMigrations.Register(migrateLists, nil, "1798600009_anime_lists.go")
	core.AppMigrations.Register(migrateAvatarPreviews, nil, "1798600010_previews.go")
	core.AppMigrations.Register(migrateListOperations, nil, "1798600011_list_ops.go")
	core.AppMigrations.Register(migrateStreams, nil, "1798600012_streams.go")
	app := pocketbase.New()
	app.OnRecordAuthRequest("users").BindFunc(login)
	app.OnRecordAuthWithOAuth2Request("users").BindFunc(func(e *core.RecordAuthWithOAuth2RequestEvent) error {
		if e.Auth != nil || e.OAuth2User.Email == "" || (e.ProviderName != "google" && e.ProviderName != "github") {
			return e.ForbiddenError("Verified provider email required", nil)
		}
		e.CreateData = nil
		e.OAuth2User.AvatarURL = ""
		return e.Next()
	})
	app.OnServe().BindFunc(func(e *core.ServeEvent) error {
		if err := startPush(e.App); err != nil {
			return err
		}
		if err := configure(e.App); err != nil {
			return err
		}
		if err := mountPanel(e); err != nil {
			return err
		}
		e.Router.POST("/api/ani/providers", providers)
		e.Router.POST("/api/ani/delete-account", deleteAccount).Bind(apis.RequireAuth("users"))
		e.Router.POST("/api/ani/friends", friends).Bind(apis.RequireAuth("users"))
		e.Router.POST("/api/ani/lists", animeLists)
		e.Router.POST("/api/ani/profile", updateProfile).Bind(apis.RequireAuth("users"))
		e.Router.POST("/api/ani/mail", func(r *core.RequestEvent) error {
			return r.JSON(200, map[string]bool{"enabled": r.App.Settings().SMTP.Enabled})
		})
		e.Router.POST("/api/ani/v1", func(r *core.RequestEvent) error { return r.Error(426, "Update AniParser to sync", nil) })
		e.Router.POST("/api/ani/v2", exchange).Bind(apis.RequireAuth("users"))
		return e.Next()
	})
	if err := app.Start(); err != nil {
		log.Fatal(err)
	}
}
