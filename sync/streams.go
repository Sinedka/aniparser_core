package main

import (
	"encoding/json"
	"errors"
	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

func migrateStreams(app core.App) error {
	_, err := app.DB().NewQuery(`
 CREATE TABLE sync_generation(singleton INTEGER PRIMARY KEY CHECK(singleton=1),epoch TEXT NOT NULL);
 INSERT INTO sync_generation VALUES(1,lower(hex(randomblob(16))));
 CREATE TABLE sync_streams(owner TEXT NOT NULL,stream TEXT NOT NULL,seq INTEGER NOT NULL,
 fingerprint TEXT NOT NULL,total INTEGER NOT NULL,PRIMARY KEY(owner,stream)) WITHOUT ROWID;`).Execute()
	return err
}

var errSequence = errors.New("batch sequence mismatch")

// One durable checkpoint per installation/profile. A client has at most one
// immutable batch in flight. A duplicate reads current rows without writing.
func checkpoint(tx core.App, owner string, b Batch) (bool, error) {
	if len(b.Ops) == 0 {
		return false, nil
	}
	if !idPattern.MatchString(b.Stream) || b.Sequence < 1 {
		return false, errSequence
	}
	raw, err := json.Marshal(b.Ops)
	if err != nil {
		return false, err
	}
	hash := digest(string(raw))
	p := dbx.Params{"u": owner, "s": b.Stream, "n": b.Sequence, "h": hash, "count": len(b.Ops)}
	var n int64
	var prior string
	if err := tx.DB().NewQuery("SELECT coalesce(max(seq),0),coalesce(max(fingerprint),'') FROM sync_streams WHERE owner={:u} AND stream={:s}").Bind(p).Row(&n, &prior); err != nil {
		return false, err
	}
	if n == b.Sequence && prior == hash {
		return true, nil
	}
	if n+1 != b.Sequence {
		return false, errSequence
	}
	_, err = tx.DB().NewQuery(`INSERT INTO sync_streams VALUES({:u},{:s},{:n},{:h},{:count})
 ON CONFLICT(owner,stream) DO UPDATE SET seq=excluded.seq,fingerprint=excluded.fingerprint,total=total+excluded.total`).Bind(p).Execute()
	return false, err
}
