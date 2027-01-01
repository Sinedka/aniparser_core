package main

import (
	"crypto/rand"
	"crypto/subtle"
	"errors"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

const panelOrigin = "https://panel.aniparser.site"
const cookieName = "__Host-ani-admin"

func migratePanel(app core.App) error {
	_, err := app.DB().NewQuery(`CREATE TABLE blocked_accounts(owner TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE);
 CREATE TABLE panel_events(id INTEGER PRIMARY KEY, target TEXT NOT NULL, action TEXT NOT NULL, at INTEGER NOT NULL);
 CREATE INDEX devices_by_owner ON devices(owner,expires);`).Execute()
	return err
}

type adminPanel struct {
	key      string
	mu       sync.Mutex
	sessions map[string]time.Time
}

func mountPanel(e *core.ServeEvent) error {
	dir := os.Getenv("CREDENTIALS_DIRECTORY")
	if dir == "" {
		return nil
	}
	b, err := os.ReadFile(dir + "/panel.key")
	if os.IsNotExist(err) {
		return nil
	}
	key := strings.TrimSpace(string(b))
	if err != nil || len(key) < 40 {
		return errors.New("invalid panel credential")
	}
	p := &adminPanel{key: key, sessions: map[string]time.Time{}}
	e.Router.POST("/internal/owner", p.handle)
	return nil
}

type adminRequest struct {
	Page         int    `json:"page"`
	Filter       string `json:"filter"`
	Query        string `json:"query"`
	Email        string `json:"email"`
	Action       string `json:"action"`
	Password     string `json:"password"`
	Target       string `json:"target"`
	Device       string `json:"device"`
	Username     string `json:"username"`
	Display      string `json:"display"`
	Revision     int64  `json:"revision"`
	RemoveAvatar bool   `json:"removeAvatar"`
}

func (p *adminPanel) handle(e *core.RequestEvent) error {
	r := e.Request
	if r.Header.Get("Origin") != panelOrigin || r.Header.Get("X-Ani-Panel") != "1" || r.Host != "panel.aniparser.site" || !strings.HasPrefix(r.Header.Get("Content-Type"), "application/json") {
		return e.ForbiddenError("Forbidden", nil)
	}
	var in adminRequest
	if e.BindBody(&in) != nil {
		return e.BadRequestError("Invalid request", nil)
	}
	now := time.Now()
	token := ""
	if cookie, err := r.Cookie(cookieName); err == nil {
		token = cookie.Value
	}
	p.mu.Lock()
	for k, end := range p.sessions {
		if !now.Before(end) {
			delete(p.sessions, k)
		}
	}
	expires, valid := p.sessions[token]
	if in.Action == "login" || in.Action == "logout" {
		if in.Action == "login" && subtle.ConstantTimeCompare([]byte(p.key), []byte(in.Password)) != 1 {
			p.mu.Unlock()
			return e.UnauthorizedError("Invalid credentials", nil)
		}
		delete(p.sessions, token)
		cookie := &http.Cookie{Name: cookieName, Path: "/", HttpOnly: true, Secure: true, SameSite: http.SameSiteStrictMode, MaxAge: -1}
		if in.Action == "login" {
			cookie.Value = rand.Text() + rand.Text()
			cookie.MaxAge = 3600
			p.sessions[cookie.Value] = now.Add(time.Hour)
		}
		p.mu.Unlock()
		http.SetCookie(e.Response, cookie)
		return e.JSON(200, map[string]bool{"ok": true})
	}
	p.mu.Unlock()
	if !valid {
		return e.UnauthorizedError("Sign in", nil)
	}
	switch in.Action {
	case "list":
		if in.Page < 0 || len(in.Query) > 1024 {
			return e.BadRequestError("Invalid page", nil)
		}
		filter := "1"
		switch in.Filter {
		case "", "all":
		case "live":
			filter = "d.sessions>0"
		case "blocked":
			filter = "b.owner IS NOT NULL"
		case "unverified":
			filter = "u.verified=0"
		default:
			return e.BadRequestError("Invalid filter", nil)
		}
		search := strings.ToLower(strings.TrimPrefix(strings.TrimSpace(in.Query), "@"))
		if search != "" {
			filter += " AND (instr(lower(u.email),{:query}) OR instr(p.username,{:query}) OR instr(p.display_search,{:query}))"
		}
		const source = ` FROM users u LEFT JOIN user_profiles p ON p.owner=u.id
 LEFT JOIN blocked_accounts b ON b.owner=u.id
 LEFT JOIN (SELECT owner,max(seen) seen,count(*) sessions FROM devices WHERE expires>{:now} GROUP BY owner) d ON d.owner=u.id`
		const fields = `SELECT u.id,u.email,u.verified,u.created,coalesce(p.username,'') username,
 coalesce(p.display_name,'') display,coalesce(p.revision,0) revision,coalesce(length(p.avatar),0)>0 photo,
 b.owner IS NOT NULL blocked,coalesce(d.seen,0) seen,coalesce(d.sessions,0) sessions`
		const size = 15
		args := dbx.Params{"query": search, "now": now.Unix(), "size": size}
		var total, sessions, blocked, found int
		rows := []dbx.NullStringMap{}
		err := e.App.RunInTransaction(func(tx core.App) error {
			// Use a single database snapshot so page bounds and counts agree.
			if err := tx.DB().NewQuery("SELECT count(*),coalesce(sum(d.sessions),0),count(b.owner),count(*) FILTER(WHERE "+filter+")"+source).Bind(args).Row(&total, &sessions, &blocked, &found); err != nil {
				return err
			}
			in.Page = min(in.Page, max(0, (found-1)/size))
			args["offset"] = in.Page * size
			return tx.DB().NewQuery(fields + source + " WHERE " + filter + " ORDER BY u.created DESC,u.id DESC LIMIT {:size} OFFSET {:offset}").Bind(args).All(&rows)
		})
		if err != nil {
			return err
		}
		var ops int64
		if err = e.App.DB().NewQuery("SELECT (SELECT count(*) FROM receipts)+coalesce((SELECT sum(total) FROM sync_streams),0)").Row(&ops); err != nil {
			return err
		}
		events := []dbx.NullStringMap{}
		if err = e.App.DB().NewQuery("SELECT a.action,a.at,u.email FROM panel_events a LEFT JOIN users u ON a.target=u.id ORDER BY a.id DESC LIMIT 20").All(&events); err != nil {
			return err
		}
		var backup int64
		if fi, err := os.Stat("/var/lib/aniparser-sync/backup.ok"); err == nil {
			backup = fi.ModTime().Unix()
		}
		return e.JSON(200, map[string]any{"remaining": int(time.Until(expires).Seconds()) + 1, "users": flat(rows), "page": in.Page, "size": size, "total": total, "found": found, "sessions": sessions, "blocked": blocked,
			"ops": ops, "backup": backup, "events": flat(events), "smtp": e.App.Settings().SMTP.Enabled})
	case "devices":
		rows := []dbx.NullStringMap{}
		if err := e.App.DB().NewQuery("SELECT id,name,seen FROM devices WHERE owner={:u} AND expires>unixepoch() ORDER BY seen DESC").Bind(dbx.Params{"u": in.Target}).All(&rows); err != nil {
			return err
		}
		return e.JSON(200, flat(rows))
	case "delete":
		if subtle.ConstantTimeCompare([]byte(p.key), []byte(in.Password)) != 1 {
			return e.ForbiddenError("Confirmation required", nil)
		}
	case "block", "unblock", "revoke", "device", "edit":
	default:
		return e.BadRequestError("Unknown action", nil)
	}
	err := e.App.RunInTransaction(func(tx core.App) error {
		args := dbx.Params{"u": in.Target, "d": in.Device, "a": in.Action}
		run := func(sql string) error { _, err := tx.DB().NewQuery(sql).Bind(args).Execute(); return err }
		if err := run("INSERT INTO panel_events(target,action,at) VALUES({:u},{:a},unixepoch())"); err != nil {
			return err
		}
		user, err := tx.FindRecordById("users", in.Target)
		if err != nil {
			return e.NotFoundError("Account not found", nil)
		}
		switch in.Action {
		case "delete":
			if !strings.EqualFold(in.Email, user.Email()) || in.Email == "" {
				return e.Error(412, "Account changed", nil)
			}
			return eraseAccount(tx, user)
		case "block":
			if err := run("INSERT OR IGNORE INTO blocked_accounts VALUES({:u})"); err != nil {
				return err
			}
			fallthrough
		case "revoke":
			return run("DELETE FROM devices WHERE owner={:u}")
		case "device":
			return run("DELETE FROM devices WHERE owner={:u} AND id={:d}")
		case "unblock":
			return run("DELETE FROM blocked_accounts WHERE owner={:u}")
		case "edit":
			v := Profile{Username: in.Username, DisplayName: in.Display, Revision: in.Revision}
			if !v.normalize() {
				return e.BadRequestError("Invalid profile", nil)
			}
			old, err := readProfile(tx, in.Target)
			if err != nil {
				return err
			}
			if old.Revision != v.Revision {
				return e.Error(412, "Profile changed", nil)
			}
			if !in.RemoveAvatar {
				v.Avatar = old.Avatar
			}
			args["search"] = strings.ToLower(v.DisplayName)
			args["n"], args["m"], args["p"], args["v"] = v.Username, v.DisplayName, v.Avatar, v.Revision+1
			var taken int
			if err := tx.DB().NewQuery("SELECT count(*) FROM user_profiles WHERE username={:n} AND owner!={:u}").Bind(args).Row(&taken); err != nil {
				return err
			}
			if taken != 0 {
				return e.Error(409, "Username taken", nil)
			}
			return run(`INSERT INTO user_profiles(owner,username,display_name,avatar,revision,display_search) VALUES({:u},{:n},{:m},{:p},{:v},{:search}) ON CONFLICT(owner) DO UPDATE SET username=excluded.username,display_name=excluded.display_name,avatar=excluded.avatar,revision=excluded.revision,
 display_search=excluded.display_search,preview=CASE WHEN excluded.avatar='' THEN '' ELSE user_profiles.preview END`)
		}
		return errors.New("unknown action")
	})
	if err != nil {
		return err
	}
	return e.JSON(200, map[string]bool{"ok": true})
}
func flat(rows []dbx.NullStringMap) []map[string]string {
	result := make([]map[string]string, 0, len(rows))
	for _, r := range rows {
		m := map[string]string{}
		for k, v := range r {
			m[k] = v.String
		}
		result = append(result, m)
	}
	return result
}
