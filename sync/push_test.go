package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

func TestPushQueue(t *testing.T) {
	app := core.NewBaseApp(core.BaseAppConfig{DataDir: t.TempDir()})
	must := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	must(app.Bootstrap())
	defer app.ResetBootstrapState()
	exec := func(sql string) { t.Helper(); _, err := app.DB().NewQuery(sql).Execute(); must(err) }
	exec(`CREATE TABLE devices(id TEXT PRIMARY KEY,owner TEXT,secret TEXT,expires INTEGER);
 INSERT INTO devices VALUES ('a','alice','one',unixepoch()+60),('b','bob','two',unixepoch()+60);
 CREATE TABLE friend_notifications(seq INTEGER PRIMARY KEY,owner TEXT,unread INTEGER DEFAULT 1,created INTEGER DEFAULT(unixepoch()));`)
	must(migratePush(app))
	token := strings.Repeat("x", 100)
	bind := func(u, s, tok string) {
		must(app.RunInTransaction(func(tx core.App) error { return setPush(tx, dbx.Params{"u": u, "s": s}, tok) }))
	}
	bind("alice", "one", token)
	bind("alice", "one", token)
	bind("bob", "two", strings.Repeat("z", 100))
	check := func(sql string, want int) {
		t.Helper()
		var n int
		must(app.DB().NewQuery(sql).Row(&n))
		if n != want {
			t.Fatalf("%s got %d want %d", sql, n, want)
		}
	}
	exec("INSERT INTO friend_notifications(owner) VALUES ('alice'),('alice')")
	check("SELECT count(*) FROM push_devices WHERE seq IS NOT NULL", 1)
	check("SELECT seq FROM push_devices WHERE device='a'", 2)
	status := 503
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var body struct {
			Message struct {
				Token        string
				Data         map[string]string
				Notification any
			}
		}
		if json.NewDecoder(r.Body).Decode(&body) != nil || body.Message.Token != token || body.Message.Notification != nil || len(body.Message.Data) != 1 || body.Message.Data["type"] != "friends" {
			t.Error("wrong recipient or payload")
		}
		w.WriteHeader(status)
		if status == 404 {
			w.Write([]byte(`{"error":{"details":[{"errorCode":"UNREGISTERED"}]}}`))
		}
	}))
	defer server.Close()
	sender := pushClient{server.Client(), server.URL}
	must(sender.flush(t.Context(), app))
	check("SELECT count(*) FROM push_devices WHERE due>unixepoch() AND attempts=1", 1)
	status = 200
	exec("UPDATE push_devices SET due=0 WHERE device='a'")
	must(sender.flush(t.Context(), app))
	check("SELECT count(*) FROM push_devices WHERE due IS NOT NULL", 0)
	status = 404
	exec("INSERT INTO friend_notifications(owner) VALUES ('alice')")
	must(sender.flush(t.Context(), app))
	check("SELECT count(*) FROM push_devices WHERE device='a'", 0)
	bind("alice", "one", token)
	bind("bob", "two", token)
	check("SELECT count(*) FROM push_devices", 1)
	bind("bob", "two", "")
	check("SELECT count(*) FROM push_devices", 0)
	bind("bob", "two", token)
	exec("DELETE FROM devices WHERE id='b'")
	check("SELECT count(*) FROM push_devices", 0)
}
