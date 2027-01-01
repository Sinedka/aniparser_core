package main

import (
	"crypto/rand"
	"encoding/json"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

func migrateLists(app core.App) error {
	_, err := app.DB().NewQuery(`
 CREATE TABLE anime_lists(
 seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT UNIQUE NOT NULL, owner TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
 kind TEXT NOT NULL, title TEXT NOT NULL, description TEXT NOT NULL, audience TEXT NOT NULL,
 secret TEXT NOT NULL, items TEXT NOT NULL, size INTEGER NOT NULL, revision INTEGER NOT NULL DEFAULT 1,
 score INTEGER NOT NULL DEFAULT 0);
 CREATE INDEX lists_owner ON anime_lists(owner,seq);
 CREATE INDEX lists_new ON anime_lists(audience,seq);
 CREATE INDEX lists_best ON anime_lists(audience,kind,score,seq);
 CREATE TABLE anime_votes(list TEXT NOT NULL REFERENCES anime_lists(id) ON DELETE CASCADE,
 voter TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE, value INTEGER NOT NULL CHECK(value IN(-1,1)), PRIMARY KEY(list,voter));
 CREATE INDEX votes_user ON anime_votes(voter);
 CREATE TRIGGER vote_added AFTER INSERT ON anime_votes BEGIN UPDATE anime_lists SET score=score+NEW.value WHERE id=NEW.list; END;
 CREATE TRIGGER vote_removed AFTER DELETE ON anime_votes BEGIN UPDATE anime_lists SET score=score-OLD.value WHERE id=OLD.list; END;
 `).Execute()
	return err
}

func migrateListOperations(app core.App) error {
	_, err := app.DB().NewQuery(`ALTER TABLE anime_lists ADD COLUMN create_op TEXT;
 ALTER TABLE anime_lists ADD COLUMN create_hash TEXT;
 CREATE UNIQUE INDEX list_operations ON anime_lists(owner,create_op) WHERE create_op IS NOT NULL;`).Execute()
	return err
}

type listItem struct {
	Anime int64  `json:"anime_id"`
	Title string `json:"title"`
	Note  string `json:"note"`
}
type listRequest struct {
	Action      string     `json:"action"`
	Operation   string     `json:"operation_id"`
	ID          string     `json:"list_id"`
	Code        string     `json:"code"`
	Profile     string     `json:"profile_id"`
	Sort        string     `json:"sort"`
	Offset      int        `json:"offset"`
	Revision    int64      `json:"revision"`
	Vote        int        `json:"vote"`
	Kind        string     `json:"kind"`
	Title       string     `json:"title"`
	Description string     `json:"description"`
	Audience    string     `json:"audience"`
	Items       []listItem `json:"items"`
}
type listSummary struct {
	Presence    *friendStatus `db:"-" json:"presence,omitempty"`
	Avatar      string        `db:"avatar" json:"avatar"`
	ID          string        `db:"id" json:"list_id"`
	Kind        string        `db:"kind" json:"kind"`
	Title       string        `db:"title" json:"title"`
	Description string        `db:"description" json:"description"`
	Author      string        `db:"display_name" json:"author"`
	Username    string        `db:"username" json:"username"`
	Profile     string        `db:"public_id" json:"profile_id"`
	Mine        bool          `db:"mine" json:"mine"`
	Audience    string        `db:"audience" json:"audience"`
	Size        int           `db:"size" json:"size"`
	Score       int           `db:"score" json:"score"`
	Revision    int64         `db:"revision" json:"revision"`
}

const listFields = `SELECT l.id,l.kind,l.title,l.description,p.display_name,p.username,p.public_id,`
const listJoin = ` l.owner={:u} mine,l.audience,l.size,l.score,l.revision FROM anime_lists l JOIN user_profiles p ON p.owner=l.owner
 WHERE NOT EXISTS(SELECT 1 FROM blocked_accounts b WHERE b.owner=l.owner) AND `
const listAccess = `(l.owner={:u} OR l.audience='all' OR (l.audience='friends' AND EXISTS(
 SELECT 1 FROM friendships f WHERE f.accepted AND ((f.inviter=l.owner AND f.applicant={:u}) OR (f.applicant=l.owner AND f.inviter={:u})))))`

func listText(s *string, limit int, title bool) bool {
	*s = strings.TrimSpace(strings.ReplaceAll(*s, "\r\n", "\n"))
	return (!title || *s != "") && utf8.RuneCountInString(*s) <= limit && strings.IndexFunc(*s, func(c rune) bool {
		return (unicode.IsControl(c) && (title || c != '\n')) || unicode.In(c, unicode.Bidi_Control)
	}) < 0
}
func (r *listRequest) valid() bool {
	if (r.Kind != "top" && r.Kind != "list") || (r.Audience != "none" && r.Audience != "link" && r.Audience != "friends" && r.Audience != "all") ||
		!listText(&r.Title, 100, true) || !listText(&r.Description, 1000, false) || len(r.Items) > 100 || (len(r.Items) == 0 && r.Audience != "none") {
		return false
	}
	seen := map[int64]bool{}
	for i := range r.Items {
		it := &r.Items[i]
		if it.Anime < 1 || it.Anime > 2147483647 || seen[it.Anime] || !listText(&it.Title, 512, true) || !listText(&it.Note, 500, false) {
			return false
		}
		seen[it.Anime] = true
	}
	return true
}

func animeLists(e *core.RequestEvent) error {
	var r listRequest
	if e.BindBody(&r) != nil || r.Offset < 0 || r.Offset > 1000000 {
		return e.BadRequestError("Invalid request", nil)
	}
	uid := ""
	if e.Auth != nil && e.Auth.Collection().Name == "users" {
		uid = e.Auth.Id
	}
	result := map[string]any{}
	err := e.App.RunInTransaction(func(tx core.App) error {
		p := dbx.Params{"u": uid, "s": digest(e.Request.Header.Get("X-Session")), "id": r.ID, "code": r.Code, "profile": r.Profile, "offset": r.Offset, "rev": r.Revision}
		q := func(sql string) *dbx.Query { return tx.DB().NewQuery(sql).Bind(p) }
		if uid != "" {
			var valid int
			if err := q(`SELECT count(*) FROM devices WHERE owner={:u} AND secret={:s} AND expires>unixepoch()
 AND NOT EXISTS(SELECT 1 FROM blocked_accounts WHERE owner={:u})`).Row(&valid); err != nil {
				return err
			}
			if valid != 1 {
				return e.UnauthorizedError("Invalid session", nil)
			}
		} else if r.Action != "feed" && r.Action != "get" {
			return e.UnauthorizedError("Sign in", nil)
		}
		switch r.Action {
		case "feed", "mine", "author":
			filter := "l.audience='all'"
			if r.Action == "mine" {
				filter = "l.owner={:u}"
			}
			if r.Action == "author" {
				filter = "p.public_id={:profile} AND " + listAccess
			}
			order := "l.seq DESC"
			if r.Sort == "score" {
				filter += " AND l.kind='top'"
				order = "l.score DESC,l.seq DESC"
			}
			lists := []listSummary{}
			if err := q(listFields + "p.preview AS avatar," + listJoin + filter + " ORDER BY " + order + " LIMIT 21 OFFSET {:offset}").All(&lists); err != nil {
				return err
			}
			if len(lists) > 20 {
				lists = lists[:20]
				result["next"] = r.Offset + 20
			}
			// Keep the feed small even when many lists have the same author.
			statuses, err := friendStatuses(tx, uid)
			if err != nil {
				return err
			}
			avatars := map[string]string{}
			for i := range lists {
				id := lists[i].Profile
				lists[i].Presence = statuses[id]
				if _, ok := avatars[id]; !ok {
					avatars[id] = lists[i].Avatar
				}
				lists[i].Avatar = ""
			}
			result["avatars"] = avatars
			result["lists"] = lists
			return nil
		case "save":
			if !r.valid() {
				return e.BadRequestError("Invalid list", nil)
			}
			if r.Items == nil {
				r.Items = []listItem{}
			}
			data, err := json.Marshal(r.Items)
			if err != nil {
				return err
			}
			p["kind"], p["title"], p["desc"], p["aud"], p["items"], p["size"] = r.Kind, r.Title, r.Description, r.Audience, string(data), len(r.Items)
			p["secret"] = ""
			if r.Audience == "link" {
				p["secret"] = rand.Text()
			}
			if r.ID == "" {
				// Legacy clients omit the operation ID. New editors reuse it
				// across timeouts and receive the current state of the same list.
				p["op"], p["hash"] = nil, nil
				if r.Operation != "" {
					if !idPattern.MatchString(r.Operation) {
						return e.BadRequestError("Invalid operation", nil)
					}
					encoded, err := json.Marshal(r)
					if err != nil {
						return err
					}
					p["op"], p["hash"] = r.Operation, digest(string(encoded))
					var matches []struct {
						ID   string `db:"id"`
						Hash string `db:"create_hash"`
					}
					if err := q("SELECT id,create_hash FROM anime_lists WHERE owner={:u} AND create_op={:op}").All(&matches); err != nil {
						return err
					}
					if len(matches) > 0 {
						if matches[0].Hash != p["hash"] {
							return e.Error(409, "Operation changed", nil)
						}
						p["id"] = matches[0].ID
						break
					}
				}
				var profile, count int
				if err := q("SELECT (SELECT count(*) FROM user_profiles WHERE owner={:u}), (SELECT count(*) FROM anime_lists WHERE owner={:u})").Row(&profile, &count); err != nil {
					return err
				}
				if profile == 0 {
					return e.Error(412, "Profile required", nil)
				}
				if count >= 100 {
					return e.Error(422, "List limit", nil)
				}
				r.ID = rand.Text()
				p["id"] = r.ID
				_, err = q(`INSERT INTO anime_lists(id,owner,kind,title,description,audience,secret,items,size,create_op,create_hash)
 VALUES({:id},{:u},{:kind},{:title},{:desc},{:aud},{:secret},{:items},{:size},{:op},{:hash})`).Execute()
				if err != nil {
					return err
				}
			} else {
				res, err := q(`UPDATE anime_lists SET title={:title},description={:desc},items={:items},size={:size},
 secret=CASE WHEN audience='link' AND {:aud}='link' THEN secret ELSE {:secret} END,
 audience={:aud},revision=revision+1 WHERE id={:id} AND owner={:u} AND revision={:rev} AND kind={:kind}`).Execute()
				if err != nil {
					return err
				}
				if n, _ := res.RowsAffected(); n != 1 {
					return e.Error(409, "List changed", nil)
				}
			}
		case "delete":
			if _, err := q("DELETE FROM anime_votes WHERE list IN (SELECT id FROM anime_lists WHERE id={:id} AND owner={:u} AND revision={:rev})").Execute(); err != nil {
				return err
			}
			res, err := q("DELETE FROM anime_lists WHERE id={:id} AND owner={:u} AND revision={:rev}").Execute()
			if err != nil {
				return err
			}
			if n, _ := res.RowsAffected(); n != 1 {
				return e.Error(409, "List changed", nil)
			}
			return nil
		case "vote", "get":
		default:
			return e.BadRequestError("Unknown action", nil)
		}
		var found []listSummary
		if err := q(listFields + "p.avatar," + listJoin + "l.id={:id} AND (" + listAccess + " OR (l.audience='link' AND l.secret={:code} AND l.secret!=''))").All(&found); err != nil {
			return err
		}
		if len(found) == 0 {
			return e.NotFoundError("Unavailable", nil)
		}
		item := found[0]
		statuses, err := friendStatuses(tx, uid)
		if err != nil {
			return err
		}
		item.Presence = statuses[item.Profile]
		if r.Action == "vote" {
			if item.Kind != "top" || r.Vote < -1 || r.Vote > 1 {
				return e.BadRequestError("Invalid vote", nil)
			}
			if _, err := q("DELETE FROM anime_votes WHERE list={:id} AND voter={:u}").Execute(); err != nil {
				return err
			}
			if r.Vote != 0 {
				p["v"] = r.Vote
				if _, err := q("INSERT INTO anime_votes VALUES({:id},{:u},{:v})").Execute(); err != nil {
					return err
				}
			}
		}
		var data, secret string
		var vote int
		if err := q(`SELECT items,secret,score,coalesce((SELECT value FROM anime_votes WHERE list={:id} AND voter={:u}),0)
 FROM anime_lists WHERE id={:id}`).Row(&data, &secret, &item.Score, &vote); err != nil {
			return err
		}
		result["list"], result["items"], result["vote"] = item, json.RawMessage(data), vote
		if item.Mine && item.Audience == "link" {
			result["code"] = secret
		}
		return nil
	})
	if err != nil {
		return err
	}
	return e.JSON(200, result)
}
