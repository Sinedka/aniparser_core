package main

import "strings"

// Recognise decimal episode numbers in the same form as Core alerts.
// Compare decimal strings directly so long or fractional labels never round.
func episodeParts(label string) (string, string, bool) {
	label = strings.Trim(label, " \t\r\n")
	whole, fraction, _ := strings.Cut(label, ".")
	if whole == "" && fraction == "" {
		return "", "", false
	}
	for _, part := range []string{whole, fraction} {
		for _, c := range part {
			if c < '0' || c > '9' {
				return "", "", false
			}
		}
	}
	return strings.TrimLeft(whole, "0"), strings.TrimRight(fraction, "0"), true
}

func laterProgress(before, after Progress) bool {
	if before.Episode == after.Episode {
		return after.Time > before.Time
	}
	a, af, okA := episodeParts(after.Episode)
	b, bf, okB := episodeParts(before.Episode)
	if !okA || !okB {
		return false
	}
	if len(a) != len(b) {
		return len(a) > len(b)
	}
	if a != b {
		return a > b
	}
	if af != bf {
		return af > bf
	}
	return after.Time > before.Time
}
