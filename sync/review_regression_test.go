package main

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/jpeg"
	"math/rand/v2"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
	"github.com/pocketbase/pocketbase/tools/router"
)

func reviewApp(t *testing.T) (core.App, *core.Record) {
	t.Helper()
	app := core.NewBaseApp(core.BaseAppConfig{DataDir: t.TempDir()})
	if err := app.Bootstrap(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { app.ResetBootstrapState() })
	for _, m := range []func(core.App) error{migrate, migrateProfiles, migratePanel, migrateFriends, migrateNotifications, migrateInvites, migratePush, migrateSocial, migrateBio, migrateLists, migrateListOperations, migrateStreams} {
		if err := m(app); err != nil {
			t.Fatal(err)
		}
	}
	collection, err := app.FindCollectionByNameOrId("users")
	if err != nil {
		t.Fatal(err)
	}
	u := core.NewRecord(collection)
	u.SetEmail("review@example.com")
	u.SetPassword("syntheticOnlyAAA99")
	if err := app.Save(u); err != nil {
		t.Fatal(err)
	}
	reviewExec(t, app, `INSERT INTO devices VALUES ('d',{:u},{:s},'Android',unixepoch(),unixepoch()+1000);
 INSERT INTO user_profiles(owner,username,display_name,avatar,revision) VALUES({:u},'alice','Алиса','',1)`, dbx.Params{"u": u.Id, "s": digest("test")})
	return app, u
}
func reviewExec(t *testing.T, app core.App, sql string, args dbx.Params) {
	t.Helper()
	for _, stmt := range strings.Split(sql, ";\n") {
		if _, err := app.DB().NewQuery(stmt).Bind(args).Execute(); err != nil {
			t.Fatal(stmt, err)
		}
	}
}
func reviewRequest(app core.App, u *core.Record, fn func(*core.RequestEvent) error, body string) (string, error) {
	e := &core.RequestEvent{App: app, Auth: u}
	e.Request = httptest.NewRequest("POST", "https://panel.aniparser.site/", strings.NewReader(body))
	e.Request.Header.Set("Content-Type", "application/json")
	e.Request.Header.Set("X-Session", "test")
	e.Request.Header.Set("X-Ani-Panel", "1")
	e.Request.Header.Set("Origin", panelOrigin)
	e.Request.AddCookie(&http.Cookie{Name: cookieName, Value: "synthetic"})
	w := httptest.NewRecorder()
	e.Response = w
	err := fn(e)
	return w.Body.String(), err
}
func reviewStatus(t *testing.T, err error, want int) {
	t.Helper()
	var api *router.ApiError
	if !errors.As(err, &api) || api.Status != want {
		t.Fatalf("expected %d, got %v", want, err)
	}
}

func TestReviewEpisodeConflict(t *testing.T) {
	for _, tc := range []struct {
		a, b     string
		old, new int
		want     bool
	}{
		{"2", "02", 12, 90, true}, {"2", "2.0", 12, 90, true}, {"02", "2", 12, 9, false},
		{"02.01", "2.0100", 12, 90, true}, {"2", "2.5", 90, 1, true},
		{"9", "10", 90, 1, true}, {"10", "9", 1, 90, false}, {"3.11", "3.2", 2, 1, true},
		{"OVA", "OVA", 1, 2, true}, {"OVA", "SP", 1, 2, false}, {"1", "1e0", 1, 2, false},
		{"1234567890123456789", "1234567890123456788", 1, 2, false},
	} {
		prev, _ := json.Marshal(Progress{1, int64(tc.old), tc.a, "A", "B"})
		next, _ := json.Marshal(Progress{1, int64(tc.new), tc.b, "A", "B"})
		op := Op{ID: strings.Repeat("a", 32), Key: "p:1", Base: 1, Value: next}
		if !valid(op) || wins(op, Row{Key: "p:1", Rev: 2, Data: string(prev)}) != tc.want {
			t.Errorf("%+v", tc)
		}
	}
}

func TestReviewSessionError(t *testing.T) {
	app, u := reviewApp(t)
	reviewExec(t, app, "CREATE TRIGGER artificial_failure BEFORE UPDATE ON devices BEGIN SELECT RAISE(FAIL,'disk failure'); END", nil)
	_, err := reviewRequest(app, u, friends, `{"action":"inbox"}`)
	var api *router.ApiError
	if err == nil || errors.As(err, &api) {
		t.Fatalf("expected database error: %v", err)
	}
	reviewExec(t, app, "DROP TRIGGER artificial_failure", nil)
	if _, err = reviewRequest(app, u, friends, `{"action":"inbox"}`); err != nil {
		t.Fatal(err)
	}
	reviewExec(t, app, "UPDATE devices SET expires=0", nil)
	_, err = reviewRequest(app, u, friends, `{"action":"inbox"}`)
	reviewStatus(t, err, 401)
}

func TestReviewListReplay(t *testing.T) {
	app, u := reviewApp(t)
	if err := migrateAvatarPreviews(app); err != nil {
		t.Fatal(err)
	}
	const draft = `{"action":"save","operation_id":"00000000000000000000000000000001","kind":"list","audience":"none","title":"Test","items":[]}`
	ids := make(chan string, 4)
	var wg sync.WaitGroup
	for range 4 {
		wg.Go(func() {
			body, err := reviewRequest(app, u, animeLists, draft)
			if err != nil {
				t.Error(err)
				return
			}
			var out struct {
				List listSummary `json:"list"`
			}
			if err := json.Unmarshal([]byte(body), &out); err != nil {
				t.Error(err)
				return
			}
			if out.List.Revision != 1 || out.List.ID == "" {
				t.Error(body)
			}
			ids <- out.List.ID
		})
	}
	wg.Wait()
	close(ids)
	if len(ids) != 4 {
		t.Fatal("missing response")
	}
	id := <-ids
	for other := range ids {
		if other != id {
			t.Fatal("duplicate")
		}
	}
	if err := app.ResetBootstrapState(); err != nil {
		t.Fatal(err)
	}
	if err := app.Bootstrap(); err != nil {
		t.Fatal(err)
	}
	if body, err := reviewRequest(app, u, animeLists, draft); err != nil || !strings.Contains(body, id) {
		t.Fatalf("restart replay %v %s", err, body)
	}
	_, err := reviewRequest(app, u, animeLists, strings.Replace(draft, "Test", "Changed", 1))
	reviewStatus(t, err, 409)
	var n int
	if err := app.DB().NewQuery("SELECT count(*) FROM anime_lists").Row(&n); err != nil || n != 1 {
		t.Fatalf("rows %d: %v", n, err)
	}
}

func TestReviewPreviews(t *testing.T) {
	app, u := reviewApp(t)
	var b bytes.Buffer
	im := image.NewRGBA(image.Rect(0, 0, 512, 512))
	rng := rand.New(rand.NewPCG(42, 42))
	for i := range im.Pix {
		im.Pix[i] = byte(rng.UintN(48))
	}
	if err := jpeg.Encode(&b, im, &jpeg.Options{Quality: 80}); err != nil {
		t.Fatal(err)
	}
	p := Profile{Username: "alice", DisplayName: "Алиса", Avatar: base64.StdEncoding.EncodeToString(b.Bytes()), Revision: 1}
	if !p.normalize() {
		t.Fatal("invalid fixture")
	}
	for i := 1; i <= 100; i++ {
		id := fmt.Sprintf("%015d", i)
		reviewExec(t, app, `INSERT INTO users(id,email,password,tokenKey) VALUES({:id},{:email},'x',{:id});
 INSERT INTO user_profiles(owner,username,display_name,avatar,revision) VALUES({:id},{:name},'A',{:a},1);
 INSERT INTO friendships(id,inviter,applicant,accepted) VALUES({:id},{:u},{:id},1)`, dbx.Params{"id": id, "name": "user" + id, "email": id + "@example.com", "u": u.Id, "a": p.Avatar})
	}
	if err := migrateAvatarPreviews(app); err != nil {
		t.Fatal(err)
	}
	for _, mode := range []string{"people", "preview"} {
		for range 4 {
			start := time.Now()
			body, err := reviewRequest(app, u, friends, fmt.Sprintf(`{"action":"list","section":%q}`, mode))
			if err != nil {
				t.Fatal(err)
			}
			t.Log(mode, time.Since(start), len(body))
			var result map[string]json.RawMessage
			if err = json.Unmarshal([]byte(body), &result); err != nil {
				t.Fatal(err)
			}
			var people []connection
			if err = json.Unmarshal(result[mode], &people); err != nil {
				t.Fatal(err)
			}
			want := 100
			if mode == "preview" {
				want = 5
			}
			if len(people) != want || people[0].Username == "" || people[0].Avatar == "" || len(people[0].Avatar) >= 8192 || people[0].Presence == nil {
				t.Fatalf("bad preview: %d rows, %.200s", len(people), body)
			}
		}
	}
	for _, avatar := range []string{p.Avatar, ""} {
		p.Avatar = avatar
		encoded, _ := json.Marshal(p)
		if _, err := reviewRequest(app, u, updateProfile, string(encoded)); err != nil {
			t.Fatal(err)
		}
		p.Revision++
		var preview string
		if err := app.DB().NewQuery("SELECT preview FROM user_profiles WHERE owner={:u}").Bind(dbx.Params{"u": u.Id}).Row(&preview); err != nil || (preview == "") != (avatar == "") {
			t.Fatal("avatar revision", err)
		}
	}
}

func TestReviewPanelPages(t *testing.T) {
	app, u := reviewApp(t)
	if err := migrateAvatarPreviews(app); err != nil {
		t.Fatal(err)
	}
	panel := adminPanel{sessions: map[string]time.Time{"synthetic": time.Now().Add(time.Hour)}}
	var all map[string]bool
	for _, n := range []int{15, 1500, 15000} {
		reviewExec(t, app, `WITH RECURSIVE seq(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM seq WHERE i+1<{:n})
 INSERT OR IGNORE INTO users(id,email,password,tokenKey) SELECT printf('%015d',i),printf('user%d@example.com',i),'x',printf('%015d',i) FROM seq`, dbx.Params{"n": n})
		all = map[string]bool{}
		for page := 0; page < min(n/15, 2); page++ {
			body, err := reviewRequest(app, u, panel.handle, fmt.Sprintf(`{"action":"list","page":%d}`, page))
			if err != nil {
				t.Fatal(err)
			}
			var result struct {
				Users                        []map[string]string
				Total, Found, Sessions, Page int
			}
			if err = json.Unmarshal([]byte(body), &result); err != nil {
				t.Fatal(err)
			}
			if result.Total != n || result.Found != n || result.Sessions != 1 || len(result.Users) != 15 || result.Page != page {
				t.Fatalf("wrong page %.200s", body)
			}
			for _, row := range result.Users {
				if all[row["id"]] {
					t.Fatal("repeated id")
				}
				all[row["id"]] = true
			}
			t.Log(n, page, len(body))
		}
	}
	body, err := reviewRequest(app, u, panel.handle, `{"action":"list","query":"АЛИСА","filter":"live","page":100}`)
	if err != nil || !strings.Contains(body, "review@example.com") || !strings.Contains(body, `"found":1`) {
		t.Fatal(err, body)
	}
	_, err = reviewRequest(app, u, panel.handle, `{"action":"list","filter":"unknown"}`)
	reviewStatus(t, err, 400)
}
func TestReviewPushParallel(t *testing.T) {
	app, u := reviewApp(t)
	for i := 0; i < 21; i++ {
		id := fmt.Sprint(i)
		reviewExec(t, app, `INSERT INTO devices VALUES({:id},{:u},{:id},'Android',unixepoch(),unixepoch()+1000);
 INSERT INTO push_devices(device,token) VALUES({:id},{:id})`, dbx.Params{"u": u.Id, "id": id})
	}
	reviewExec(t, app, `INSERT INTO users(id,email,password,tokenKey) VALUES('newfriend','friend@example.com','x','friend');
 INSERT INTO friendships(id,inviter,applicant) VALUES('r',{:u},'newfriend')`, dbx.Params{"u": u.Id})
	var active, peak atomic.Int32
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := active.Add(1)
		defer active.Add(-1)
		for old := peak.Load(); n > old; old = peak.Load() {
			if peak.CompareAndSwap(old, n) {
				break
			}
		}
		time.Sleep(50 * time.Millisecond)
		w.WriteHeader(200)
	}))
	defer server.Close()
	sender := pushClient{server.Client(), server.URL}
	start := time.Now()
	if err := sender.flush(t.Context(), app); err != nil {
		t.Fatal(err)
	}
	t.Log("flush", time.Since(start), "peak", peak.Load())
	var due int
	if err := app.DB().NewQuery("SELECT count(*) FROM push_devices WHERE due IS NOT NULL").Row(&due); err != nil || due != 1 || peak.Load() < 2 || peak.Load() > 4 {
		t.Fatalf("%v due=%d peak=%d", err, due, peak.Load())
	}
	ctx, cancel := context.WithCancel(t.Context())
	cancel()
	if !errors.Is(sender.flush(ctx, app), context.Canceled) {
		t.Fatal("expected cancelled flush")
	}
}

// A successful HTTP response may arrive after a token rotation or enqueue.
// Neither the replacement token nor the newer event belongs to this job.
func TestPushInFlightUpdate(t *testing.T) {
	app, u := reviewApp(t)
	reviewExec(t, app, `INSERT INTO push_devices(device,token) VALUES('d','first');
 INSERT INTO users(id,email,password,tokenKey) VALUES('newfriend','friend@example.com','x','friend');
 INSERT INTO friendships(id,inviter,applicant) VALUES('r',{:u},'newfriend')`, dbx.Params{"u": u.Id})
	var calls atomic.Int32
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		sql := "UPDATE push_devices SET token='second' WHERE device='d'"
		if calls.Add(1) == 2 {
			sql = "UPDATE push_devices SET seq=seq+1 WHERE device='d'"
		}
		if _, err := app.DB().NewQuery(sql).Execute(); err != nil {
			t.Error(err)
		}
		w.WriteHeader(200)
	}))
	defer server.Close()
	sender := pushClient{server.Client(), server.URL}
	for seq := 1; seq <= 2; seq++ {
		if err := sender.flush(t.Context(), app); err != nil {
			t.Fatal(err)
		}
		var pending int
		if err := app.DB().NewQuery("SELECT count(*) FROM push_devices WHERE token='second' AND due IS NOT NULL AND seq={:seq}").Bind(dbx.Params{"seq": seq}).Row(&pending); err != nil || pending != 1 {
			t.Fatalf("seq=%d pending=%d %v", seq, pending, err)
		}
	}
}
