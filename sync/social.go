package main

import (
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

func migrateSocial(app core.App) error {
	_, err := app.DB().NewQuery(`
 ALTER TABLE user_profiles ADD COLUMN public_id TEXT;
 UPDATE user_profiles SET public_id=lower(hex(randomblob(16)));
 CREATE UNIQUE INDEX public_profiles ON user_profiles(public_id);
 CREATE TRIGGER public_profile_id AFTER INSERT ON user_profiles WHEN NEW.public_id IS NULL BEGIN
 UPDATE user_profiles SET public_id=lower(hex(randomblob(16))) WHERE owner=NEW.owner;
 END;
 CREATE TABLE profile_visibility(owner TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
 section TEXT NOT NULL, audience TEXT NOT NULL CHECK(audience IN ('all','friends','none')),PRIMARY KEY(owner,section));
 CREATE TABLE profile_hearts(owner TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
 viewer TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,PRIMARY KEY(owner,viewer),CHECK(owner<>viewer));
 CREATE INDEX hearts_viewer ON profile_hearts(viewer);
 CREATE TABLE profile_presence(device TEXT PRIMARY KEY REFERENCES devices(id) ON DELETE CASCADE,
 anime INTEGER NOT NULL,title TEXT NOT NULL,updated INTEGER NOT NULL);
 CREATE TRIGGER clear_presence AFTER DELETE ON devices BEGIN DELETE FROM profile_presence WHERE device=OLD.id; END;
 `).Execute()
	return err
}

// Only opaque public identifiers leave the service. They survive handle changes.
func profileOwner(tx core.App, id string) (string, error) {
	if !idPattern.MatchString(id) {
		return "", nil
	}
	var owner string
	err := tx.DB().NewQuery("SELECT coalesce(max(owner),'') FROM user_profiles p WHERE public_id={:id} AND NOT EXISTS(SELECT 1 FROM blocked_accounts b WHERE b.owner=p.owner)").Bind(dbx.Params{"id": id}).Row(&owner)
	return owner, err
}

// Status values are the indices in Core's persistent collection array.
var profileLists = map[string]string{
	"favorites": "k LIKE 'f:%' AND data='true'",
	"history":   "k LIKE 'h:%' AND data='true'",
	"planned":   "k LIKE 's:%' AND data='0'",
	"watching":  "k LIKE 's:%' AND data='1'",
	"completed": "k LIKE 's:%' AND data='2'",
	"dropped":   "k LIKE 's:%' AND data='3'",
}

func visibility(tx core.App, owner string) (map[string]string, error) {
	settings := map[string]string{"activity": "friends"}
	for key := range profileLists {
		settings[key] = "friends"
	}
	var rows []struct {
		Section  string `db:"section"`
		Audience string `db:"audience"`
	}
	err := tx.DB().NewQuery("SELECT section,audience FROM profile_visibility WHERE owner={:o}").Bind(dbx.Params{"o": owner}).All(&rows)
	for _, row := range rows {
		settings[row.Section] = row.Audience
	}
	return settings, err
}

func socialProfile(tx core.App, e *core.RequestEvent, r friendRequest, p dbx.Params, result map[string]any) error {
	uid := e.Auth.Id
	q := func(sql string) *dbx.Query { return tx.DB().NewQuery(sql).Bind(p) }
	if r.Action == "privacy" || r.Action == "set_privacy" {
		if r.Action == "set_privacy" {
			if (profileLists[r.Section] == "" && r.Section != "activity") || (r.Visibility != "all" && r.Visibility != "friends" && r.Visibility != "none") {
				return e.BadRequestError("Invalid visibility", nil)
			}
			p["section"], p["audience"] = r.Section, r.Visibility
			if _, err := q("INSERT OR REPLACE INTO profile_visibility VALUES({:u},{:section},{:audience})").Execute(); err != nil {
				return err
			}
			if r.Section == "activity" && r.Visibility == "none" {
				if _, err := q("DELETE FROM profile_presence WHERE device IN (SELECT id FROM devices WHERE owner={:u})").Execute(); err != nil {
					return err
				}
			}
		}
		settings, err := visibility(tx, uid)
		result["privacy"] = settings
		return err
	}
	if r.Action == "presence" {
		if r.Anime < 0 || r.Anime > 2147483647 || utf8.RuneCountInString(r.Title) > 512 || strings.IndexFunc(r.Title, func(c rune) bool { return unicode.IsControl(c) || unicode.In(c, unicode.Bidi_Control) }) >= 0 {
			return e.BadRequestError("Invalid activity", nil)
		}
		if _, err := q("DELETE FROM profile_presence WHERE updated<=unixepoch()-75 OR device IN (SELECT id FROM devices WHERE owner={:u} AND secret={:s})").Execute(); err != nil {
			return err
		}
		if !r.Online {
			return nil
		}
		if r.Anime == 0 {
			r.Title = ""
		}
		p["a"], p["t"] = r.Anime, r.Title
		_, err := q(`INSERT INTO profile_presence SELECT id,{:a},{:t},unixepoch() FROM devices
    WHERE owner={:u} AND secret={:s} AND NOT EXISTS(SELECT 1 FROM profile_visibility
    WHERE owner={:u} AND section='activity' AND audience='none')`).Execute()
		return err
	}
	owner, err := profileOwner(tx, r.ProfileID)
	if err != nil {
		return err
	}
	if owner == "" {
		return e.NotFoundError("Profile unavailable", nil)
	}
	p["o"] = owner
	if r.Action == "heart" {
		if owner == uid || r.Liked == nil {
			return e.BadRequestError("Invalid heart", nil)
		}
		sql := "DELETE FROM profile_hearts WHERE owner={:o} AND viewer={:u}"
		if *r.Liked {
			sql = "INSERT OR IGNORE INTO profile_hearts VALUES({:o},{:u})"
		}
		if _, err = q(sql).Execute(); err != nil {
			return err
		}
	}
	var relation, state string
	if err = q(`SELECT coalesce(max(id),''),coalesce(max(CASE WHEN accepted THEN 'friend'
 WHEN inviter={:u} THEN 'incoming' ELSE 'outgoing' END),'none') FROM friendships
 WHERE (inviter={:u} AND applicant={:o}) OR (inviter={:o} AND applicant={:u})`).Row(&relation, &state); err != nil {
		return err
	}
	settings, err := visibility(tx, owner)
	if err != nil {
		return err
	}
	allowed := func(key string) bool {
		return owner == uid || settings[key] == "all" || (settings[key] == "friends" && state == "friend")
	}
	if r.Action == "profile_list" {
		filter, ok := profileLists[r.Section]
		if !ok || r.Before < 0 {
			return e.BadRequestError("Invalid list", nil)
		}
		if !allowed(r.Section) {
			return e.ForbiddenError("Private list", nil)
		}
		p["before"] = r.Before
		var rows []struct {
			ID  int64 `db:"anime"`
			Rev int64 `db:"rev"`
		}
		if err = q("SELECT CAST(substr(k,3) AS INTEGER) anime,rev FROM entries WHERE owner={:o} AND " + filter + " AND ({:before}=0 OR rev<{:before}) ORDER BY rev DESC LIMIT 41").All(&rows); err != nil {
			return err
		}
		if len(rows) > 40 {
			rows = rows[:40]
			result["next"] = rows[39].Rev
		}
		ids := make([]int64, 0, len(rows))
		for _, row := range rows {
			ids = append(ids, row.ID)
		}
		result["ids"] = ids
		return nil
	}
	var hearts, liked int
	if err = q("SELECT count(*),coalesce(max(viewer={:u}),0) FROM profile_hearts WHERE owner={:o}").Row(&hearts, &liked); err != nil {
		return err
	}
	result["hearts"], result["liked"] = hearts, liked == 1
	if r.Action == "heart" {
		return nil
	}
	profile, err := readProfile(tx, owner)
	if err != nil {
		return err
	}
	result["display_name"], result["username"], result["avatar"] = profile.DisplayName, profile.Username, profile.Avatar
	result["state"], result["relation"] = state, relation
	counts := map[string]int{}
	for key, filter := range profileLists {
		if !allowed(key) {
			continue
		}
		var count int
		if err = q("SELECT count(*) FROM entries WHERE owner={:o} AND " + filter).Row(&count); err != nil {
			return err
		}
		counts[key] = count
	}
	result["lists"] = counts
	if allowed("activity") {
		var rows []struct {
			Anime int64  `db:"anime" json:"anime_id"`
			Title string `db:"title" json:"title"`
		}
		if err = q(`SELECT anime,title FROM profile_presence a JOIN devices d ON a.device=d.id
    WHERE d.owner={:o} AND d.expires>unixepoch() AND a.updated>unixepoch()-75
    ORDER BY (anime>0) DESC,updated DESC LIMIT 1`).All(&rows); err != nil {
			return err
		}
		result["activity"] = nil
		if len(rows) > 0 {
			result["activity"] = rows[0]
		}
	}
	return nil
}
