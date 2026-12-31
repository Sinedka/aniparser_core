package main

import (
	"crypto/rand"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
	"github.com/pocketbase/pocketbase/tools/security"
)

func migrateFriends(app core.App) error {
	_, err := app.DB().NewQuery(`
 CREATE TABLE friend_links(owner TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
  code TEXT UNIQUE NOT NULL, expires INTEGER NOT NULL);
 CREATE TABLE friendships(id TEXT PRIMARY KEY,
  inviter TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  applicant TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  accepted INTEGER NOT NULL DEFAULT 0, created INTEGER NOT NULL DEFAULT(unixepoch()),
  CHECK(inviter<>applicant));
 CREATE UNIQUE INDEX friends_pair ON friendships(min(inviter,applicant),max(inviter,applicant));
 CREATE INDEX friends_inviter ON friendships(inviter,accepted);
 CREATE INDEX friends_applicant ON friendships(applicant,accepted);
 CREATE TABLE suggestions(id TEXT PRIMARY KEY, relation TEXT NOT NULL REFERENCES friendships(id) ON DELETE CASCADE,
  sender TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  anime INTEGER NOT NULL, title TEXT NOT NULL, thanked INTEGER NOT NULL DEFAULT 0,
  sent INTEGER NOT NULL DEFAULT(unixepoch()), UNIQUE(relation,sender,anime));
 CREATE INDEX suggestions_sender ON suggestions(sender,sent);
 `).Execute()
	return err
}

type friendRequest struct {
	ProfileID  string `json:"profile_id"`
	Section    string `json:"section"`
	Visibility string `json:"visibility"`
	Online     bool   `json:"online"`
	Liked      *bool  `json:"liked"`
	Before     int64  `json:"before"`
	PushToken  string `json:"push_token"`
	Seq        int64  `json:"seq"`
	Action     string `json:"action"`
	Code       string `json:"code"`
	Relation   string `json:"relation"`
	Suggestion string `json:"suggestion"`
	Anime      int64  `json:"anime_id"`
	Title      string `json:"title"`
}
type connection struct {
	ProfileID string `db:"public_id" json:"profile_id"`
	Relation  string `db:"id" json:"relation"`
	Name      string `db:"display_name" json:"display_name"`
	Username  string `db:"username" json:"username"`
	State     string `db:"state" json:"state"`
}
type recommendation struct {
	ID       string `db:"id" json:"suggestion"`
	Relation string `db:"relation" json:"relation"`
	Anime    int64  `db:"anime" json:"anime_id"`
	Title    string `db:"title" json:"title"`
	Mine     bool   `db:"mine" json:"mine"`
	Thanked  bool   `db:"thanked" json:"thanked"`
}

func friends(e *core.RequestEvent) error {
	var r friendRequest
	if e.BindBody(&r) != nil {
		return e.BadRequestError("Invalid request", nil)
	}
	uid := e.Auth.Id
	result := map[string]any{}
	action := func(tx core.App) error {
		args := dbx.Params{"u": uid, "s": digest(e.Request.Header.Get("X-Session")), "r": r.Relation, "i": r.Suggestion}
		query := func(sql string) *dbx.Query { return tx.DB().NewQuery(sql).Bind(args) }
		once := func(sql string) error {
			res, err := query(sql).Execute()
			if err != nil {
				return err
			}
			if n, _ := res.RowsAffected(); n != 1 {
				return e.NotFoundError("Unavailable", nil)
			}
			return nil
		}
		if err := once("UPDATE devices SET seen=unixepoch() WHERE owner={:u} AND secret={:s} AND expires>unixepoch()"); err != nil {
			return e.UnauthorizedError("Invalid session", nil)
		}
		switch r.Action {
		case "profile", "profile_list", "heart", "privacy", "set_privacy", "presence":
			return socialProfile(tx, e, r, args, result)
		case "push_register", "push_unregister":
			if r.Action == "push_register" && !validPushToken.MatchString(r.PushToken) {
				return e.BadRequestError("Invalid push token", nil)
			}
			if r.Action == "push_unregister" {
				r.PushToken = ""
			}
			return setPush(tx, args, r.PushToken)
		case "inbox", "read", "read_all":
			return inbox(tx, uid, r, result)
		case "list", "list_shared":
			var hearts int
			if err := query("SELECT count(*) FROM profile_hearts WHERE owner={:u}").Row(&hearts); err != nil {
				return err
			}
			result["hearts"] = hearts
			people := []connection{}
			if err := query(`SELECT f.id,p.display_name,p.username,p.public_id,
     CASE WHEN f.accepted THEN 'friend' WHEN f.inviter={:u} THEN 'incoming' ELSE 'outgoing' END state
     FROM friendships f JOIN user_profiles p ON p.owner=CASE WHEN f.inviter={:u} THEN f.applicant ELSE f.inviter END
     WHERE f.inviter={:u} OR f.applicant={:u} ORDER BY f.created DESC,f.rowid DESC`).All(&people); err != nil {
				return err
			}
			items := []recommendation{}
			if err := query(`SELECT s.id,s.relation,s.anime,s.title,s.sender={:u} mine,s.thanked FROM suggestions s
     JOIN friendships f ON f.id=s.relation WHERE f.accepted AND (f.inviter={:u} OR f.applicant={:u})
     ORDER BY s.sent DESC,s.rowid DESC`).All(&items); err != nil {
				return err
			}
			var expiry int64
			var hash, sealed string
			if err := query(`SELECT coalesce(max(expires),0),coalesce(max(code),''),coalesce(max(sealed),'')
              FROM friend_links WHERE owner={:u} AND (expires>unixepoch() OR sealed<>'')`).Row(&expiry, &hash, &sealed); err != nil {
				return err
			}
			if hash != "" {
				result["link_version"] = hash[:16]
			} else {
				result["link_version"] = ""
			}
			if sealed != "" {
				result["reusable"] = true
				if r.Action == "list_shared" {
					result["url"] = recoverInvite(tx, sealed, hash)
				} else {
					// Old clients use a positive timestamp to enable revocation.
					expiry = 253402300799
				}
			}
			result["people"], result["suggestions"], result["expires"] = people, items, expiry
			return nil
		case "revoke":
			_, err := query("DELETE FROM friend_links WHERE owner={:u}").Execute()
			return err
		case "create", "create_shared", "preview", "request", "request_profile":
			var profile int
			if err := query("SELECT count(*) FROM user_profiles WHERE owner={:u}").Row(&profile); err != nil {
				return err
			}
			if profile == 0 {
				return e.Error(412, "Profile required", nil)
			}
			if r.Action == "create" || r.Action == "create_shared" {
				code := rand.Text()
				args["c"] = digest(code)
				args["sealed"] = ""
				if r.Action == "create_shared" {
					key, err := inviteKey(tx, true)
					if err != nil {
						return err
					}
					sealed, err := security.Encrypt([]byte(code), key)
					if err != nil {
						return err
					}
					args["sealed"] = sealed
					result["reusable"] = true
				}
				if err := once(`INSERT INTO friend_links(owner,code,expires,sealed)
                  VALUES({:u},{:c},CASE WHEN {:sealed}='' THEN unixepoch()+86400 ELSE 0 END,{:sealed})
                  ON CONFLICT(owner) DO UPDATE SET code=excluded.code,expires=excluded.expires,sealed=excluded.sealed`); err != nil {
					return err
				}
				result["link_version"] = digest(code)[:16]
				result["url"] = invitePrefix + code
				return nil
			}
			var owner string
			if r.Action == "request_profile" {
				var err error
				owner, err = profileOwner(tx, r.ProfileID)
				if err != nil {
					return err
				}
			} else {
				if len(r.Code) != 26 {
					return e.BadRequestError("Invalid invite", nil)
				}
				args["c"] = digest(r.Code)

				if err := query(`SELECT coalesce(max(l.owner),'') FROM friend_links l WHERE code={:c} AND (expires>unixepoch() OR sealed<>'')
    AND NOT EXISTS(SELECT 1 FROM blocked_accounts WHERE owner=l.owner)`).Row(&owner); err != nil {
					return err
				}
			}
			if owner == "" {
				return e.Error(410, "Expired invite", nil)
			}
			if owner == uid {
				return e.BadRequestError("Own invite", nil)
			}
			args["o"] = owner
			var exists int
			if err := query(`SELECT count(*) FROM friendships WHERE (inviter={:o} AND applicant={:u}) OR (inviter={:u} AND applicant={:o})`).Row(&exists); err != nil {
				return err
			}
			if exists > 0 {
				return e.Error(409, "Already connected", nil)
			}
			if r.Action == "preview" {
				p, err := readProfile(tx, owner)
				if err != nil {
					return err
				}
				var publicID string
				if err := query("SELECT public_id FROM user_profiles WHERE owner={:o}").Row(&publicID); err != nil {
					return err
				}
				result["profile_id"] = publicID
				result["username"], result["display_name"], result["avatar"] = p.Username, p.DisplayName, p.Avatar
				return nil
			}
			var total int
			if err := query(`SELECT max((SELECT count(*) FROM friendships WHERE inviter={:u} OR applicant={:u}),
      (SELECT count(*) FROM friendships WHERE inviter={:o} OR applicant={:o}))`).Row(&total); err != nil {
				return err
			}
			if total >= 100 {
				return e.Error(422, "Friend limit", nil)
			}
			if r.Action == "request" {
				if _, err := query("DELETE FROM friend_links WHERE code={:c} AND sealed=''").Execute(); err != nil {
					return err
				}
			}
			args["id"] = rand.Text()
			return once("INSERT INTO friendships(id,inviter,applicant) VALUES({:id},{:o},{:u})")
		case "accept":
			return once("UPDATE friendships SET accepted=1 WHERE id={:r} AND inviter={:u} AND accepted=0")
		case "decline", "cancel", "remove":
			condition := map[string]string{"decline": "inviter={:u} AND accepted=0", "cancel": "applicant={:u} AND accepted=0", "remove": "(inviter={:u} OR applicant={:u}) AND accepted=1"}[r.Action]
			if err := once("DELETE FROM friendships WHERE id={:r} AND " + condition); err != nil {
				return err
			}
			_, err := query("DELETE FROM suggestions WHERE relation={:r}").Execute()
			return err
		case "recommend":
			title := strings.TrimSpace(r.Title)
			if r.Anime < 1 || r.Anime > 2147483647 || title == "" || utf8.RuneCountInString(title) > 240 ||
				strings.IndexFunc(title, func(c rune) bool { return unicode.IsControl(c) || unicode.In(c, unicode.Bidi_Control) }) >= 0 {
				return e.BadRequestError("Invalid anime", nil)
			}
			var peer string
			if err := query(`SELECT coalesce(max(CASE WHEN inviter={:u} THEN applicant ELSE inviter END),'') FROM friendships
    WHERE id={:r} AND accepted=1 AND (inviter={:u} OR applicant={:u})`).Row(&peer); err != nil {
				return err
			}
			if peer == "" {
				return e.NotFoundError("Not friends", nil)
			}
			args["a"], args["t"], args["id"], args["peer"] = r.Anime, title, rand.Text(), peer
			var count, dupe int
			if err := query(`SELECT count(*),coalesce(max(anime={:a}),0) FROM suggestions WHERE relation={:r} AND sender={:u}`).Row(&count, &dupe); err != nil {
				return err
			}
			if dupe != 0 {
				return e.Error(409, "Already sent", nil)
			}
			if count >= 10 {
				return e.Error(422, "Suggestion limit", nil)
			}
			return once(`INSERT INTO suggestions(id,relation,sender,anime,title)
    SELECT {:id},{:r},{:u},{:a},{:t} WHERE NOT EXISTS(SELECT 1 FROM blocked_accounts WHERE owner={:peer})`)
		case "thank", "dismiss":
			condition := " WHERE id={:i} AND relation IN (SELECT id FROM friendships WHERE accepted AND (inviter={:u} OR applicant={:u}))"
			if r.Action == "thank" {
				return once("UPDATE suggestions SET thanked=1" + condition + " AND sender<>{:u}")
			}
			return once("DELETE FROM suggestions" + condition)
		default:
			return e.BadRequestError("Invalid action", nil)
		}
	}
	err := e.App.RunInTransaction(func(tx core.App) error {
		if err := action(tx); err != nil {
			return err
		}
		var unread int
		if err := unreadCount(tx, uid, &unread); err != nil {
			return err
		}
		result["unread_notifications"] = unread
		return nil
	})
	if err != nil {
		return err
	}
	return e.JSON(200, result)
}
