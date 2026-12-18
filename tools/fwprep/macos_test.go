// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"encoding/hex"
	"math"
	"reflect"
	"regexp"
	"testing"

	"github.com/blacktop/go-plist"
)

// Known PBKDF2-HMAC-SHA512 vectors (cross-checked against an independent
// implementation): the login password check and the seeded darwin account
// both derive keys with this, so a silent change locks the user out.
func TestPBKDF2SHA512Vectors(t *testing.T) {
	for _, tc := range []struct {
		password, salt string
		iter, keyLen   int
		want           string
	}{
		{"password", "salt", 1, 64, "867f70cf1ade02cff3752599a3a53dc4af34c7a669815ae5d513554e1c8cf252c02d470a285a0501bad999bfe943c08f050235d7d68b1da55e63f73b60a57fce"},
		{"password", "salt", 2, 64, "e1d9c16aa681708a45f5c7c4e215ceb66e011a2e9f0040713f18aefdb866d53cf76cab2868a39b9f7840edce4fef5a82be67335c77a6068e04112754f27ccf4e"},
		{"password", "salt", 4096, 64, "d197b1b33db0143e018b12f3d1d1479e6cdebdcc97c5c0f87f6902e072f457b5143f30602641b3d55cd335988cb36b84376060ecd532e039b742a239434af2d5"},
		// Longer than one 64-byte block, so the block index is exercised.
		{"passwordPASSWORDpassword", "saltSALTsaltSALTsaltSALTsaltSALTsalt", 4096, 100, "8c0511f4c6e597c6ac6315d8f0362e225f3c501495ba23b868c005174dc4ee71115b59f9e60cd9532fa33e0f75aefe30225c583a186cd82bd4daea9724a3d3b804f75bdd41494fa324cab24bcc680fb3b96a30cf5d21fac3c2875913919f3399b1d9ce7e"},
		{"", "", 1, 32, "6d2ecbbbfb2e6dcd7056faf9af6aa06eae594391db983279a6bf27e0eb228614"},
		{"pass", "salt", 1, 20, "d88a7654a9d4c3fde76fe6666b63c07ed23f6b4a"},
	} {
		got := pbkdf2SHA512([]byte(tc.password), []byte(tc.salt), tc.iter, tc.keyLen)
		want, err := hex.DecodeString(tc.want)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(got, want) {
			t.Errorf("pbkdf2SHA512(%q, %q, %d, %d) = %x, want %x",
				tc.password, tc.salt, tc.iter, tc.keyLen, got, want)
		}
	}
}

func TestPBKDF2SHA512Shape(t *testing.T) {
	full := pbkdf2SHA512([]byte("darwin"), []byte("salt"), 100, 128)
	if len(full) != 128 {
		t.Fatalf("keyLen 128 gave %d bytes", len(full))
	}
	// A shorter key is a prefix of a longer one, and the second block is
	// not a repeat of the first.
	short := pbkdf2SHA512([]byte("darwin"), []byte("salt"), 100, 64)
	if !bytes.Equal(short, full[:64]) {
		t.Error("64-byte key is not the prefix of the 128-byte key")
	}
	if bytes.Equal(full[:64], full[64:]) {
		t.Error("second block repeats the first")
	}
	if got := pbkdf2SHA512([]byte("darwin"), []byte("salt"), 100, 0); len(got) != 0 {
		t.Errorf("keyLen 0 gave %d bytes", len(got))
	}
	// Password, salt and iteration count all feed the result.
	for name, got := range map[string][]byte{
		"password":   pbkdf2SHA512([]byte("root"), []byte("salt"), 100, 64),
		"salt":       pbkdf2SHA512([]byte("darwin"), []byte("pepper"), 100, 64),
		"iterations": pbkdf2SHA512([]byte("darwin"), []byte("salt"), 101, 64),
	} {
		if bytes.Equal(got, short) {
			t.Errorf("changing the %s did not change the key", name)
		}
	}
}

func TestMacVolumeUUID(t *testing.T) {
	format := regexp.MustCompile(`^DAC0[0-9A-F]{8}-0000-4000-8000-000000000001$`)
	seen := map[string]string{}
	for _, bsd := range []string{"disk0s1", "disk0s2", "disk1s1", ""} {
		uuid := macVolumeUUID(bsd)
		if !format.MatchString(uuid) {
			t.Errorf("macVolumeUUID(%q) = %q, not the expected shape", bsd, uuid)
		}
		if again := macVolumeUUID(bsd); again != uuid {
			t.Errorf("macVolumeUUID(%q) not stable: %q then %q", bsd, uuid, again)
		}
		if other, dup := seen[uuid]; dup {
			t.Errorf("macVolumeUUID(%q) and (%q) both gave %q", other, bsd, uuid)
		}
		seen[uuid] = bsd
	}
}

func TestIsMacTree(t *testing.T) {
	for model, want := range map[string]bool{
		"MacBookAir10,1": true,
		"Mac":            true,
		"iPhone14,7":     false,
		"macbookair10,1": false,
		"":               false,
	} {
		dt := &dtNode{props: []dtProp{{name: "model", value: []byte(model + "\x00")}}}
		if got := isMacTree(dt); got != want {
			t.Errorf("isMacTree(model %q) = %v, want %v", model, got, want)
		}
	}
	if isMacTree(&dtNode{}) {
		t.Error("isMacTree with no model property = true")
	}
	// A model property without the NUL terminator still reads whole.
	dt := &dtNode{props: []dtProp{{name: "model", value: []byte("Macmini9,1")}}}
	if !isMacTree(dt) {
		t.Error("isMacTree with unterminated model = false")
	}
}

func TestPlistInt(t *testing.T) {
	for _, tc := range []struct {
		v    any
		want int
		ok   bool
	}{
		{42, 42, true},
		{-1, -1, true},
		{int64(-9223372036854775808), math.MinInt, true},
		{uint64(7), 7, true},
		{uint64(math.MaxInt), math.MaxInt, true},
		{uint64(math.MaxInt) + 1, 0, false},
		{uint64(math.MaxUint64), 0, false},
		{42.0, 0, false},
		{"42", 0, false},
		{true, 0, false},
		{nil, 0, false},
		{[]any{42}, 0, false},
	} {
		got, ok := plistInt(tc.v)
		if got != tc.want || ok != tc.ok {
			t.Errorf("plistInt(%#v) = %d, %v; want %d, %v", tc.v, got, ok, tc.want, tc.ok)
		}
	}
}

func TestPlistStringSlice(t *testing.T) {
	if got := plistStringSlice([]string{"a", "", "b"}); !reflect.DeepEqual(got, []string{"a", "", "b"}) {
		t.Errorf("[]string input = %q", got)
	}
	// The result is a copy: mutating it must not reach the source.
	src := []string{"a", "b"}
	got := plistStringSlice(src)
	got[0] = "changed"
	if src[0] != "a" {
		t.Error("plistStringSlice aliases its []string input")
	}
	// Non-strings in a plist array are dropped, empty strings kept.
	if got := plistStringSlice([]any{"a", 1, "", nil, "b"}); !reflect.DeepEqual(got, []string{"a", "", "b"}) {
		t.Errorf("mixed []any input = %q", got)
	}
	if got := plistStringSlice([]any{}); got == nil || len(got) != 0 {
		t.Errorf("empty []any = %#v, want empty non-nil", got)
	}
	for _, v := range []any{nil, "a", 1, map[string]any{}} {
		if got := plistStringSlice(v); got != nil {
			t.Errorf("plistStringSlice(%#v) = %q, want nil", v, got)
		}
	}
}

func TestPlistNonEmptyStringSlice(t *testing.T) {
	for _, tc := range []struct {
		v    any
		want bool
	}{
		{[]string{"a"}, true},
		{[]string{"", "a"}, true},
		{[]string{""}, false},
		{[]string{}, false},
		{[]any{"", 1, "a"}, true},
		{[]any{"", 1, nil}, false},
		{[]any{}, false},
		{"a", false},
		{nil, false},
	} {
		if got := plistNonEmptyStringSlice(tc.v); got != tc.want {
			t.Errorf("plistNonEmptyStringSlice(%#v) = %v, want %v", tc.v, got, tc.want)
		}
	}
}

func TestMacJobProgram(t *testing.T) {
	for _, tc := range []struct {
		job  map[string]any
		want string
	}{
		{map[string]any{"Program": "/bin/launchd"}, "/bin/launchd"},
		// Program wins over ProgramArguments.
		{map[string]any{"Program": "/bin/a", "ProgramArguments": []any{"/bin/b"}}, "/bin/a"},
		// An empty or non-string Program falls back to the arguments.
		{map[string]any{"Program": "", "ProgramArguments": []any{"/bin/b", "-x"}}, "/bin/b"},
		{map[string]any{"Program": 1, "ProgramArguments": []any{"/bin/b"}}, "/bin/b"},
		{map[string]any{"ProgramArguments": []any{"/bin/b"}}, "/bin/b"},
		{map[string]any{"ProgramArguments": []any{}}, ""},
		// Only the first argument counts, even when it is not a string.
		{map[string]any{"ProgramArguments": []any{1, "/bin/b"}}, ""},
		{map[string]any{}, ""},
		{nil, ""},
	} {
		if got := macJobProgram(tc.job); got != tc.want {
			t.Errorf("macJobProgram(%v) = %q, want %q", tc.job, got, tc.want)
		}
	}
}

// A wallpaper section selecting only the linked "default" provider, as
// macOS ships it; mutate copies to build the rejected variants.
func linkedDefaultSection() map[string]any {
	return map[string]any{
		"Type": "linked",
		"Linked": map[string]any{
			"Content": map[string]any{
				"Choices": []any{map[string]any{"Provider": "default"}},
			},
		},
	}
}

func TestMacWallpaperSectionIsLinkedDefault(t *testing.T) {
	if !macWallpaperSectionIsLinkedDefault(linkedDefaultSection()) {
		t.Fatal("the shipped default section was rejected")
	}
	reject := map[string]func(map[string]any){
		"not linked":       func(s map[string]any) { s["Type"] = "individual" },
		"missing type":     func(s map[string]any) { delete(s, "Type") },
		"desktop override": func(s map[string]any) { s["Desktop"] = map[string]any{} },
		"idle override":    func(s map[string]any) { s["Idle"] = map[string]any{} },
		"missing linked":   func(s map[string]any) { delete(s, "Linked") },
		"linked not a map": func(s map[string]any) { s["Linked"] = "default" },
		"missing content": func(s map[string]any) {
			delete(s["Linked"].(map[string]any), "Content")
		},
		"no choices": func(s map[string]any) {
			s["Linked"].(map[string]any)["Content"].(map[string]any)["Choices"] = []any{}
		},
		"two choices": func(s map[string]any) {
			c := s["Linked"].(map[string]any)["Content"].(map[string]any)
			c["Choices"] = append(c["Choices"].([]any), map[string]any{"Provider": "default"})
		},
		"custom provider": func(s map[string]any) {
			choices := s["Linked"].(map[string]any)["Content"].(map[string]any)["Choices"].([]any)
			choices[0].(map[string]any)["Provider"] = "com.apple.wallpaper.choice.image"
		},
		"choice not a map": func(s map[string]any) {
			s["Linked"].(map[string]any)["Content"].(map[string]any)["Choices"] = []any{"default"}
		},
	}
	for name, mutate := range reject {
		sec := linkedDefaultSection()
		mutate(sec)
		if macWallpaperSectionIsLinkedDefault(sec) {
			t.Errorf("%s: accepted, want rejected", name)
		}
	}
	for _, v := range []any{nil, "linked", map[string]any(nil)} {
		if macWallpaperSectionIsLinkedDefault(v) {
			t.Errorf("macWallpaperSectionIsLinkedDefault(%#v) = true", v)
		}
	}
}

func TestMacWallpaperStoreIsSystemDefault(t *testing.T) {
	marshal := func(doc map[string]any) []byte {
		t.Helper()
		raw, err := plist.Marshal(doc, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		return raw
	}
	// The untouched store: linked default everywhere, no per-Space or
	// per-display customization.
	if !macWallpaperStoreIsSystemDefault(marshal(map[string]any{
		"AllSpacesAndDisplays": linkedDefaultSection(),
		"SystemDefault":        linkedDefaultSection(),
		"Spaces":               map[string]any{},
		"Displays":             map[string]any{},
	})) {
		t.Error("the untouched store was rejected")
	}
	// SystemDefault, Spaces and Displays may be absent entirely.
	if !macWallpaperStoreIsSystemDefault(marshal(map[string]any{
		"AllSpacesAndDisplays": linkedDefaultSection(),
	})) {
		t.Error("a store with only AllSpacesAndDisplays was rejected")
	}
	custom := linkedDefaultSection()
	custom["Type"] = "individual"
	for name, doc := range map[string]map[string]any{
		"custom all-spaces": {"AllSpacesAndDisplays": custom},
		"custom system default": {
			"AllSpacesAndDisplays": linkedDefaultSection(),
			"SystemDefault":        custom,
		},
		"per-space entry": {
			"AllSpacesAndDisplays": linkedDefaultSection(),
			"Spaces":               map[string]any{"space-1": linkedDefaultSection()},
		},
		"per-display entry": {
			"AllSpacesAndDisplays": linkedDefaultSection(),
			"Displays":             map[string]any{"display-1": linkedDefaultSection()},
		},
		"spaces not a map": {
			"AllSpacesAndDisplays": linkedDefaultSection(),
			"Spaces":               "space-1",
		},
		"missing all-spaces": {"SystemDefault": linkedDefaultSection()},
		"empty document":     {},
	} {
		if macWallpaperStoreIsSystemDefault(marshal(doc)) {
			t.Errorf("%s: accepted, want rejected", name)
		}
	}
	for _, raw := range [][]byte{nil, []byte("not a plist")} {
		if macWallpaperStoreIsSystemDefault(raw) {
			t.Errorf("macWallpaperStoreIsSystemDefault(%q) = true", raw)
		}
	}
}

// The happy path through applyMacLaunchdPruning is covered in
// launchd_test.go; this pins the malformed-entry handling directly.
func TestPruneMacSystemLibraryTreeStateMalformed(t *testing.T) {
	bundle := func(id, serviceType string) map[string]any {
		return map[string]any{"_infoPlist": map[string]any{
			"CFBundleIdentifier": id,
			"XPCService":         map[string]any{"ServiceType": serviceType},
		}}
	}
	kept := bundle("com.example.kept", "Application")
	consolidated := bundle("com.apple.audio.SandboxHelper", "Application")
	doc := map[string]any{
		"SystemLibraryTreeState": map[string]any{
			"entry": map[string]any{"_serviceBundles": []any{
				bundle("com.apple.audio.AUHostingService.x86-64", "Application"),
				kept,
				consolidated,
				"not-a-bundle",
				map[string]any{"_infoPlist": map[string]any{}},
			}},
			"no-bundles":   map[string]any{},
			"empty-bundle": map[string]any{"_serviceBundles": []any{}},
			"not-a-map":    "entry",
		},
	}
	pruneMacSystemLibraryTreeState(doc)

	tree := doc["SystemLibraryTreeState"].(map[string]any)
	bundles := tree["entry"].(map[string]any)["_serviceBundles"].([]any)
	if len(bundles) != 4 {
		t.Fatalf("kept %d bundles, want 4 (the x86-64 one dropped): %v", len(bundles), bundles)
	}
	for _, raw := range bundles {
		sb, ok := raw.(map[string]any)
		if !ok {
			continue
		}
		if id := sb["_infoPlist"].(map[string]any)["CFBundleIdentifier"]; id == "com.apple.audio.AUHostingService.x86-64" {
			t.Error("the dropped x86-64 bundle survived")
		}
	}
	// The consolidated service is rescoped in place; others are untouched.
	xpc := consolidated["_infoPlist"].(map[string]any)["XPCService"].(map[string]any)
	if xpc["ServiceType"] != "User" {
		t.Errorf("consolidated ServiceType = %v, want User", xpc["ServiceType"])
	}
	xpc = kept["_infoPlist"].(map[string]any)["XPCService"].(map[string]any)
	if xpc["ServiceType"] != "Application" {
		t.Errorf("kept ServiceType = %v, want Application", xpc["ServiceType"])
	}

	// Documents without the tree, or with a malformed one, are left alone.
	for _, doc := range []map[string]any{
		{},
		{"SystemLibraryTreeState": "tree"},
		nil,
	} {
		pruneMacSystemLibraryTreeState(doc) // must not panic
	}
}
