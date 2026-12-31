package main

import (
	"encoding/json"
	"testing"
)

func TestProgress(t *testing.T) {
	const progress = `{"anime_id":1,"player":"P","dubber":"D","time":100,"episode":"3"}`
	r := Row{"p:1", 5, progress}
	for _, tc := range []struct {
		base  int64
		value string
		want  bool
	}{
		{4, `{"episode":"3","time":80}`, false},
		{5, `{"episode":"3","time":80}`, true},
		{4, `{"episode":"4","time":1}`, true},
		{4, `{"episode":"2","time":200}`, false},
		{4, "null", false}, {5, "null", true},
	} {
		if wins(Op{Key: r.Key, Base: tc.base, Value: json.RawMessage(tc.value)}, r) != tc.want {
			t.Fatal(tc)
		}
	}
}
func TestValidation(t *testing.T) {
	for _, tc := range []struct {
		key, value string
		want       bool
	}{
		{"e:1", `{"generation":"0123456789abcdef0123456789abcdef","title":"A","player":"P","dub":"D"}`, true},
		{"e:1", `{"generation":"0123456789abcdef0123456789abcdef","title":"A","player":"P"}`, false},
		{"e:1", "null", true},
		{"s:1", "4", false}, {"s:1", "2", true}, {"p:1", `{"anime_id":1}`, false},
		{"f:1", "null", true}, {"a:bufferSeconds", "90", false}, {"a:quality", "null", true},
		{"a:speed", "null", false}, {"h:0", "true", false}, {"f:9223372036854775808", "true", false},
	} {
		if valid(Op{"0123456789abcdef0123456789abcdef", tc.key, 0, json.RawMessage(tc.value)}) != tc.want {
			t.Fatal(tc)
		}
	}
}
