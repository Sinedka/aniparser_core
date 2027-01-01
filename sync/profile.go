package main

import (
	"bytes"
	"encoding/base64"
	"image"
	"image/jpeg"
	"regexp"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/pocketbase/dbx"
	"github.com/pocketbase/pocketbase/core"
)

type Profile struct {
	Bio         string `db:"bio" json:"bio"`
	Username    string `db:"username" json:"username"`
	DisplayName string `db:"display_name" json:"display_name"`
	Avatar      string `db:"avatar" json:"avatar"`
	Revision    int64  `db:"revision" json:"revision"`
}

func migrateProfiles(app core.App) error {
	_, err := app.DB().NewQuery(`CREATE TABLE user_profiles(
 owner TEXT PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
 username TEXT COLLATE NOCASE UNIQUE NOT NULL, display_name TEXT NOT NULL,
 avatar TEXT NOT NULL, revision INTEGER NOT NULL)`).Execute()
	return err
}

// Backfill in small batches. Loading every full-size JPEG together can
// exceed the service memory budget even with a few thousand profiles.
func migrateAvatarPreviews(app core.App) error {
	if _, err := app.DB().NewQuery(`ALTER TABLE user_profiles ADD COLUMN preview TEXT NOT NULL DEFAULT '';
 ALTER TABLE user_profiles ADD COLUMN display_search TEXT NOT NULL DEFAULT '';`).Execute(); err != nil {
		return err
	}
	last := ""
	for {
		var rows []struct {
			Owner  string `db:"owner"`
			Avatar string `db:"avatar"`
			Name   string `db:"display_name"`
		}
		if err := app.DB().NewQuery("SELECT owner,avatar,display_name FROM user_profiles WHERE owner>{:last} ORDER BY owner LIMIT 16").Bind(dbx.Params{"last": last}).All(&rows); err != nil {
			return err
		}
		if len(rows) == 0 {
			return nil
		}
		for _, row := range rows {
			_, err := app.DB().NewQuery("UPDATE user_profiles SET preview={:preview},display_search={:search} WHERE owner={:owner}").Bind(dbx.Params{
				"owner": row.Owner, "preview": avatarPreview(row.Avatar), "search": strings.ToLower(row.Name),
			}).Execute()
			if err != nil {
				return err
			}
			last = row.Owner
		}
	}
}

func migrateBio(app core.App) error {
	_, err := app.DB().NewQuery("ALTER TABLE user_profiles ADD COLUMN bio TEXT NOT NULL DEFAULT ''").Execute()
	return err
}

var handle = regexp.MustCompile("^[a-z0-9_]{3,24}$")

func (p *Profile) normalize() bool {
	p.Username = strings.ToLower(strings.TrimSpace(p.Username))
	p.DisplayName = strings.TrimSpace(p.DisplayName)
	if !handle.MatchString(p.Username) || p.DisplayName == "" || utf8.RuneCountInString(p.DisplayName) > 48 || p.Revision < 0 {
		return false
	}
	for _, r := range p.DisplayName {
		if unicode.IsControl(r) || unicode.In(r, unicode.Bidi_Control) {
			return false
		}
	}
	p.Bio = strings.TrimSpace(strings.ReplaceAll(p.Bio, "\r\n", "\n"))
	if utf8.RuneCountInString(p.Bio) > 300 || strings.IndexFunc(p.Bio, func(r rune) bool {
		return (r != '\n' && unicode.IsControl(r)) || unicode.In(r, unicode.Bidi_Control)
	}) >= 0 {
		return false
	}
	if p.Avatar == "" {
		return true
	}
	if len(p.Avatar) > 180000 {
		return false
	}
	data, err := base64.StdEncoding.DecodeString(p.Avatar)
	if err != nil {
		return false
	}
	size, err := jpeg.DecodeConfig(bytes.NewReader(data))
	if err != nil || size.Width != size.Height || size.Width > 512 || size.Width < 1 {
		return false
	}
	img, err := jpeg.Decode(bytes.NewReader(data))
	if err != nil {
		return false
	}
	// Re-encode rather than persist EXIF coordinates or arbitrary trailing bytes.
	var out bytes.Buffer
	if jpeg.Encode(&out, img, &jpeg.Options{Quality: 86}) != nil {
		return false
	}
	p.Avatar = base64.StdEncoding.EncodeToString(out.Bytes())
	return len(p.Avatar) <= 180000
}
func readProfile(app core.App, owner string) (Profile, error) {
	var rows []Profile
	err := app.DB().NewQuery("SELECT username,display_name,avatar,revision,bio FROM user_profiles WHERE owner={:u}").Bind(dbx.Params{"u": owner}).All(&rows)
	if len(rows) == 0 {
		return Profile{}, err
	}
	return rows[0], err
}
func updateProfile(e *core.RequestEvent) error {
	// Older clients omit bio. An explicitly empty value clears it.
	var input struct {
		Profile
		Bio *string `json:"bio"`
	}
	if e.BindBody(&input) != nil {
		return e.BadRequestError("Invalid profile", nil)
	}
	p := input.Profile
	if input.Bio != nil {
		p.Bio = *input.Bio
	}
	if !p.normalize() {
		return e.BadRequestError("Invalid profile", nil)
	}
	preview := avatarPreview(p.Avatar)
	err := e.App.RunInTransaction(func(tx core.App) error {
		args := dbx.Params{"u": e.Auth.Id, "s": digest(e.Request.Header.Get("X-Session")), "n": p.Username, "d": p.DisplayName, "a": p.Avatar, "v": p.Revision}
		res, err := tx.DB().NewQuery("UPDATE devices SET seen=unixepoch() WHERE owner={:u} AND secret={:s} AND expires>unixepoch()").Bind(args).Execute()
		if err != nil {
			return err
		}
		if count, _ := res.RowsAffected(); count != 1 {
			return e.UnauthorizedError("Session expired", nil)
		}
		current, err := readProfile(tx, e.Auth.Id)
		if err != nil {
			return err
		}
		if current.Revision != p.Revision {
			return e.Error(412, "Profile changed", nil)
		}
		if input.Bio == nil {
			p.Bio = current.Bio
		}
		args["bio"], args["preview"], args["search"] = p.Bio, preview, strings.ToLower(p.DisplayName)
		var taken int
		if err = tx.DB().NewQuery("SELECT count(*) FROM user_profiles WHERE username={:n} AND owner!={:u}").Bind(args).Row(&taken); err != nil {
			return err
		}
		if taken != 0 {
			return e.Error(409, "Username taken", nil)
		}
		_, err = tx.DB().NewQuery(`INSERT INTO user_profiles(owner,username,display_name,avatar,revision,bio,preview,display_search)
 VALUES({:u},{:n},{:d},{:a},{:v}+1,{:bio},{:preview},{:search}) ON CONFLICT(owner) DO UPDATE SET
 username=excluded.username,display_name=excluded.display_name,avatar=excluded.avatar,revision=excluded.revision,bio=excluded.bio,preview=excluded.preview,display_search=excluded.display_search`).Bind(args).Execute()
		return err
	})
	if err != nil {
		return err
	}
	p.Revision++
	return e.JSON(200, p)
}

// Stored avatars are square JPEGs already validated by normalize.
func avatarPreview(avatar string) string {
	if len(avatar) < 8192 {
		return avatar
	}
	data, err := base64.StdEncoding.DecodeString(avatar)
	if err != nil {
		return ""
	}
	src, err := jpeg.Decode(bytes.NewReader(data))
	if err != nil {
		return ""
	}
	const size = 80
	thumb := image.NewRGBA(image.Rect(0, 0, size, size))
	for y := 0; y < size; y++ {
		for x := 0; x < size; x++ {
			thumb.Set(x, y, src.At(x*src.Bounds().Dx()/size, y*src.Bounds().Dy()/size))
		}
	}
	var out bytes.Buffer
	if jpeg.Encode(&out, thumb, &jpeg.Options{Quality: 84}) != nil {
		return ""
	}
	return base64.StdEncoding.EncodeToString(out.Bytes())
}
