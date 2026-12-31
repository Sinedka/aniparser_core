package main

import (
	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

// Triggers keep delivery atomic even for actions sent by older clients.
func migrateNotifications(app core.App) error {
	_, err := app.DB().NewQuery(`
 CREATE TABLE friend_notifications(
 seq INTEGER PRIMARY KEY AUTOINCREMENT,
 owner TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
 relation TEXT NOT NULL REFERENCES friendships(id) ON DELETE CASCADE,
 suggestion TEXT REFERENCES suggestions(id) ON DELETE CASCADE,
 kind TEXT NOT NULL,
 created INTEGER NOT NULL DEFAULT(unixepoch()),
 unread INTEGER NOT NULL DEFAULT 1);
 CREATE INDEX notifications_owner ON friend_notifications(owner,seq);
 CREATE INDEX notifications_relation ON friend_notifications(relation);
 CREATE INDEX notifications_suggestion ON friend_notifications(suggestion);
 CREATE TRIGGER notifications_limit AFTER INSERT ON friend_notifications BEGIN
 DELETE FROM friend_notifications WHERE owner=NEW.owner AND seq<=(
 SELECT seq FROM friend_notifications WHERE owner=NEW.owner ORDER BY seq DESC LIMIT 1 OFFSET 100);
 END;
 CREATE TRIGGER notify_request AFTER INSERT ON friendships WHEN NEW.accepted=0 BEGIN
 INSERT INTO friend_notifications(owner,relation,kind) VALUES(NEW.inviter,NEW.id,'request');
 END;
 CREATE TRIGGER notify_accept AFTER UPDATE OF accepted ON friendships WHEN NEW.accepted=1 AND OLD.accepted=0 BEGIN
 DELETE FROM friend_notifications WHERE relation=NEW.id AND kind='request';
 INSERT INTO friend_notifications(owner,relation,kind) VALUES(NEW.applicant,NEW.id,'accepted');
 END;
 CREATE TRIGGER notify_recommend AFTER INSERT ON suggestions BEGIN
 INSERT INTO friend_notifications(owner,relation,suggestion,kind)
 SELECT CASE WHEN inviter=NEW.sender THEN applicant ELSE inviter END,NEW.relation,NEW.id,'recommend'
 FROM friendships WHERE id=NEW.relation;
 END;
 CREATE TRIGGER notify_thank AFTER UPDATE OF thanked ON suggestions WHEN NEW.thanked=1 AND OLD.thanked=0 BEGIN
 INSERT INTO friend_notifications(owner,relation,suggestion,kind) VALUES(NEW.sender,NEW.relation,NEW.id,'thanks');
 END;
 CREATE TRIGGER notifications_remove AFTER DELETE ON friendships BEGIN
 DELETE FROM friend_notifications WHERE relation=OLD.id;
 END;
 CREATE TRIGGER notifications_dismiss AFTER DELETE ON suggestions BEGIN
 DELETE FROM friend_notifications WHERE suggestion=OLD.id;
 END;
 INSERT INTO friend_notifications(owner,relation,kind,created)
 SELECT inviter,id,'request',created FROM friendships WHERE accepted=0 ORDER BY created;
 `).Execute()
	return err
}

type notification struct {
	Seq      int64  `db:"seq" json:"seq"`
	Kind     string `db:"kind" json:"kind"`
	Created  int64  `db:"created" json:"created"`
	Unread   bool   `db:"unread" json:"unread"`
	Name     string `db:"display_name" json:"display_name"`
	Username string `db:"username" json:"username"`
	Relation string `db:"relation" json:"relation"`
	Title    string `db:"title" json:"title"`
	Anime    int64  `db:"anime" json:"anime_id"`
}

func unreadCount(tx core.App, uid string, count *int) error {
	return tx.DB().NewQuery("SELECT count(*) FROM friend_notifications WHERE owner={:u} AND unread=1").Bind(dbx.Params{"u": uid}).Row(count)
}

func inbox(tx core.App, uid string, r friendRequest, result map[string]any) error {
	args := dbx.Params{"u": uid, "seq": r.Seq}
	if r.Action != "inbox" {
		// Acknowledge only the visible snapshot, never a later arrival.
		sql := "UPDATE friend_notifications SET unread=0 WHERE owner={:u} AND seq={:seq}"
		if r.Action == "read_all" {
			sql = "UPDATE friend_notifications SET unread=0 WHERE owner={:u} AND seq<={:seq}"
		}
		if _, err := tx.DB().NewQuery(sql).Bind(args).Execute(); err != nil {
			return err
		}
	}
	items := []notification{}
	err := tx.DB().NewQuery(`SELECT n.seq,n.kind,n.created,n.unread,n.relation,p.username,p.display_name,
 coalesce(s.title,'') title,coalesce(s.anime,0) anime
 FROM friend_notifications n JOIN friendships f ON f.id=n.relation
 JOIN user_profiles p ON p.owner=CASE WHEN f.inviter=n.owner THEN f.applicant ELSE f.inviter END
 LEFT JOIN suggestions s ON s.id=n.suggestion
 WHERE n.owner={:u} ORDER BY n.seq DESC`).Bind(args).All(&items)
	result["notifications"] = items
	return err
}
