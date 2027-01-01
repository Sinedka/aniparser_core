package main

import (
	"fmt"
	"strings"
	"testing"

	"github.com/pocketbase/pocketbase/core"
)

func TestBoundedReplayLog(t *testing.T) {
	app := core.NewBaseApp(core.BaseAppConfig{DataDir: t.TempDir()})
	must := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	must(app.Bootstrap())
	defer app.ResetBootstrapState()
	must(migrate(app))
	must(migrateStreams(app))
	b := Batch{Stream: strings.Repeat("a", 32)}
	var row Row
	for i := 1; i <= 10000; i++ {
		b.Sequence = int64(i)
		b.Ops = []Op{{ID: fmt.Sprintf("%032x", i), Key: "f:1", Base: row.Rev, Value: []byte("true")}}
		must(app.RunInTransaction(func(tx core.App) error {
			duplicate, err := checkpoint(tx, "owner", b)
			if err != nil {
				return err
			}
			if duplicate {
				return fmt.Errorf("new batch marked duplicate")
			}
			row, err = apply(tx, "owner", b.Ops[0], duplicate)
			return err
		}))
	}
	duplicate, err := checkpoint(app, "owner", b)
	must(err)
	if !duplicate {
		t.Fatal("lost replay")
	}
	var streams, receipts, total int
	must(app.DB().NewQuery("SELECT count(*),(SELECT count(*) FROM receipts),sum(total) FROM sync_streams").Row(&streams, &receipts, &total))
	if streams != 1 || receipts != 0 || total != 10000 {
		t.Fatal(streams, receipts, total)
	}
	b.Sequence--
	if _, err = checkpoint(app, "owner", b); err != errSequence {
		t.Fatal(err)
	}
}
