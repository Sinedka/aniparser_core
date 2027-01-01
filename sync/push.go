package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sync"
	"time"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
	"golang.org/x/oauth2"
	"golang.org/x/oauth2/jwt"
)

var validPushToken = regexp.MustCompile(`^[A-Za-z0-9_:.-]{32,1000}$`)

// A single pending wakeup per session. The authenticated inbox remains authoritative.
func migratePush(app core.App) error {
	_, err := app.DB().NewQuery(`
 CREATE TABLE push_devices(device TEXT PRIMARY KEY REFERENCES devices(id) ON DELETE CASCADE,
 token TEXT UNIQUE NOT NULL, seq INTEGER, due INTEGER, attempts INTEGER NOT NULL DEFAULT 0);
 CREATE INDEX push_due ON push_devices(due);
 CREATE TRIGGER push_revoke AFTER DELETE ON devices BEGIN
 DELETE FROM push_devices WHERE device=OLD.id; END;
 CREATE TRIGGER push_enqueue AFTER INSERT ON friend_notifications WHEN NEW.unread=1 BEGIN
 UPDATE push_devices SET seq=NEW.seq,due=unixepoch(),attempts=0 WHERE device IN
 (SELECT id FROM devices WHERE owner=NEW.owner AND expires>unixepoch()); END;
 `).Execute()
	return err
}

// Called inside the same transaction as the authenticated session check.
func setPush(app core.App, p dbx.Params, token string) error {
	p["t"] = token
	if token == "" {
		_, err := app.DB().NewQuery("DELETE FROM push_devices WHERE device IN (SELECT id FROM devices WHERE owner={:u} AND secret={:s})").Bind(p).Execute()
		return err
	}
	_, err := app.DB().NewQuery(`DELETE FROM push_devices WHERE token={:t} AND device NOT IN
 (SELECT id FROM devices WHERE owner={:u} AND secret={:s});
 INSERT INTO push_devices(device,token) SELECT id,{:t} FROM devices WHERE owner={:u} AND secret={:s}
 ON CONFLICT(device) DO UPDATE SET token=excluded.token`).Bind(p).Execute()
	return err
}

type pushClient struct {
	client *http.Client
	url    string
}

func startPush(app core.App) error {
	path := filepath.Join(app.DataDir(), "fcm-service-account.json")
	raw, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var key struct {
		Type    string `json:"type"`
		Project string `json:"project_id"`
		Email   string `json:"client_email"`
		Key     string `json:"private_key"`
	}
	if json.Unmarshal(raw, &key) != nil || key.Type != "service_account" || !regexp.MustCompile(`^[a-z][a-z0-9-]{4,28}[a-z0-9]$`).MatchString(key.Project) || key.Email == "" || key.Key == "" {
		return errors.New("invalid Firebase service account")
	}
	ctx, cancel := context.WithCancel(context.Background())
	ctx = context.WithValue(ctx, oauth2.HTTPClient, &http.Client{Timeout: 12 * time.Second})
	cfg := jwt.Config{Email: key.Email, PrivateKey: []byte(key.Key), TokenURL: "https://oauth2.googleapis.com/token", Scopes: []string{"https://www.googleapis.com/auth/firebase.messaging"}}
	sender := pushClient{cfg.Client(ctx), "https://fcm.googleapis.com/v1/projects/" + key.Project + "/messages:send"}
	sender.client.Timeout = 15 * time.Second
	done := make(chan struct{})
	app.OnTerminate().BindFunc(func(e *core.TerminateEvent) error { cancel(); <-done; return e.Next() })
	go func() {
		defer close(done)
		ticker := time.NewTicker(time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				if err := sender.flush(ctx, app); err != nil && ctx.Err() == nil {
					app.Logger().Warn("FCM queue unavailable")
				}
			}
		}
	}()
	return nil
}

type pushJob struct {
	Device string `db:"device"`
	Token  string `db:"token"`
	Seq    int64  `db:"seq"`
}

func (s pushClient) flush(ctx context.Context, app core.App) error {
	var jobs []pushJob
	if err := app.DB().NewQuery(`SELECT device,token,seq FROM push_devices JOIN devices ON devices.id=device
 WHERE due<=unixepoch() AND expires>unixepoch() ORDER BY due LIMIT 20`).All(&jobs); err != nil {
		return err
	}
	// Limit concurrency independently of the SQL page size. Wait for every
	// worker before the next flush or database shutdown.
	const parallel = 4
	var workers sync.WaitGroup
	queue := make(chan pushJob, len(jobs))
	for _, j := range jobs {
		queue <- j
	}
	close(queue)
	errs := make(chan error, len(jobs))
	for range min(parallel, len(jobs)) {
		workers.Go(func() {
			for j := range queue {
				if err := s.deliver(ctx, app, j); err != nil {
					errs <- err
				}
			}
		})
	}
	workers.Wait()
	close(errs)
	return <-errs
}

func (s pushClient) deliver(ctx context.Context, app core.App, j pushJob) error {
	if ctx.Err() != nil {
		return ctx.Err()
	}
	p := dbx.Params{"device": j.Device, "t": j.Token, "seq": j.Seq}
	var unread int
	if err := app.DB().NewQuery(`SELECT count(*) FROM push_devices p JOIN devices d ON d.id=p.device
 JOIN friend_notifications n ON n.owner=d.owner WHERE p.device={:device} AND p.token={:t}
 AND p.seq={:seq} AND d.expires>unixepoch() AND n.unread=1 AND n.created>unixepoch()-86400`).Bind(p).Row(&unread); err != nil {
		return err
	}
	status := 200
	if unread > 0 {
		status = s.send(ctx, j.Token)
	}
	sql := "UPDATE push_devices SET due=NULL,seq=NULL,attempts=0"
	if status == 404 {
		sql = "DELETE FROM push_devices"
	} else if status != 200 {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		app.Logger().Warn("FCM delivery deferred", "status", status)
		sql = "UPDATE push_devices SET attempts=attempts+1,due=unixepoch()+min(3600,60 << min(attempts,6))"
	}
	// A newer event or token may have arrived during the HTTP call.
	if _, err := app.DB().NewQuery(sql + " WHERE device={:device} AND token={:t} AND seq={:seq}").Bind(p).Execute(); err != nil {
		return err
	}
	return nil
}

func (s pushClient) send(ctx context.Context, token string) int {
	body, _ := json.Marshal(map[string]any{"message": map[string]any{"token": token, "data": map[string]string{"type": "friends"}, "android": map[string]string{"priority": "HIGH", "ttl": "3600s", "collapse_key": "friends"}}})
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, s.url, bytes.NewReader(body))
	if err != nil {
		return 0
	}
	req.Header.Set("Content-Type", "application/json")
	res, err := s.client.Do(req)
	if err != nil {
		return 0
	}
	defer res.Body.Close()
	if res.StatusCode == 404 {
		var reply struct {
			Error struct{ Details []struct{ ErrorCode string } }
		}
		if json.NewDecoder(io.LimitReader(res.Body, 16384)).Decode(&reply) == nil {
			for _, d := range reply.Error.Details {
				if d.ErrorCode == "UNREGISTERED" {
					return 404
				}
			}
		}
		return 0
	}
	io.Copy(io.Discard, io.LimitReader(res.Body, 16384))
	return res.StatusCode
}
