// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"maps"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"testing"
)

// Encodings from the assembler (clang -arch arm64e).
var pauthCases = []struct {
	name     string
	in, want uint32
}{
	{"retab", 0xD65F0FFF, 0xD65F03C0},
	{"retaa", 0xD65F0BFF, 0xD65F03C0},
	{"braa x9, x13 -> br x9", 0xD71F092D, 0xD61F0120},
	{"blrab x1, x2 -> blr x1", 0xD73F0C22, 0xD63F0020},
	{"braaz x3 -> br x3", 0xD61F087F, 0xD61F0060},
	{"blrabz x4 -> blr x4", 0xD63F0C9F, 0xD63F0080},
	{"pacia x9, x13", 0xDAC101A9, insnNop},
	{"autdb x1, x2", 0xDAC11C41, insnNop},
	{"paciza x5", 0xDAC123E5, insnNop},
	{"autdzb x6", 0xDAC13FE6, insnNop},
	{"ldraa x0, [x1, #8] -> ldr", 0xF8201420, 0xF9400420},
	{"ldrab x2, [sp, #4088] -> ldr", 0xF8BFF7E2, 0xF947FFE2},
	{"ldraa x0, [x1, #-8] -> ldur", 0xF87FF420, 0xF85F8020},
	{"ldrab x0, [sp, #-256] -> ldur", 0xF8FE07E0, 0xF85003E0},
	{"ldraa x0, [x1, #-264]: no LDR takes it", 0xF87DF420, 0},
	{"ldraa x0, [x1, #-4096]: no LDR takes it", 0xF8600420, 0},
	{"ldraa x0, [x1, #8]! -> ldr pre-index", 0xF8201C20, 0xF8408C20},
	{"ldraa x0, [x1, #-256]! -> ldr pre-index", 0xF87E0C20, 0xF8500C20},
	{"ldraa x0, [x1, #248]! -> ldr pre-index", 0xF821FC20, 0xF84F8C20},
	{"ldraa x0, [x1, #256]!: no LDR takes it", 0xF8220C20, 0},
	{"xpacd x17", 0xDAC147F1, insnNop},
	{"xpaci x0: left (Options.NoPauth)", 0xDAC143E0, 0},
	{"pacga x0, x1, x2: left (Options.SoftPacga)", 0x9AC23020, 0},
	{"fjcvtzs w0, d1: left", 0x1E7E0020, 0},
	{"pacibsp: a hint, left", 0xD503237F, 0},
	{"ret", 0xD65F03C0, 0},
}

func TestHostOptions(t *testing.T) {
	hw := func(bits ...uint64) func(uint64) bool {
		return func(bit uint64) bool {
			return slices.Contains(bits, bit)
		}
	}
	for _, c := range []struct {
		name    string
		goos    string
		goarch  string
		hwcap   func(uint64) bool
		ldar    bool
		noPauth bool
		noLse2  bool
	}{
		{"Android without RCpc, PAuth or LSE2", "android", "arm64", hw(), true, true, true},
		{"Android with all", "android", "arm64", hw(hwcapLRCPC, hwcapPACA, hwcapUSCAT), false, false, false},
		{"Android without RCpc", "android", "arm64", hw(hwcapPACA, hwcapUSCAT), true, false, false},
		{"Android without PAuth", "android", "arm64", hw(hwcapLRCPC, hwcapUSCAT), false, true, false},
		{"Android without LSE2", "android", "arm64", hw(hwcapLRCPC, hwcapPACA), false, false, true},
		{"Linux without RCpc, PAuth or LSE2", "linux", "arm64", hw(), true, true, true},
		{"a Mac: the defaults", "darwin", "arm64", hw(), false, false, false},
		{"not arm64", "android", "386", hw(), false, false, false},
	} {
		got := hostOptions(c.goos, c.goarch, c.hwcap)
		if want := (Options{Ldar: c.ldar, NoPauth: c.noPauth, NoLse2: c.noLse2}); got != want {
			t.Errorf("%s: got %+v, want %+v", c.name, got, want)
		}
	}
}

func TestPlainPauth(t *testing.T) {
	for _, c := range pauthCases {
		if got := plainPauth(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// One image in an executable mapping, named name (LC_ID_DYLIB): a retab and a pacia in its
// __text, data that looks like a pacia in its __const.
func pauthImage(name string) ([]byte, mapping) {
	const base, foff = 0x180000000, 0x4000
	b := make([]byte, foff+0x3000)
	put := func(off uint64, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
	put64 := func(off uint64, v uint64) { binary.LittleEndian.PutUint64(b[off:], v) }
	const segSize, idSize = 72 + 2*80, 24 + 64
	h := uint64(foff)
	put(h, machMagic64)
	put(h+4, cpuTypeArm64)
	put(h+16, 2) // ncmds
	put(h+20, segSize+idSize)
	lc := h + 32
	put(lc, lcSegment64)
	put(lc+4, segSize)
	copy(b[lc+8:], "__TEXT")
	put(lc+64, 2) // nsects
	sect := func(s uint64, name string, addr, size uint64, flags uint32) {
		copy(b[s:], name)
		copy(b[s+16:], "__TEXT")
		put64(s+32, addr)
		put64(s+40, size)
		put(s+64, flags)
	}
	sect(lc+72, "__text", base+0x1000, 8, sectInstrPure|sectInstrSome)
	sect(lc+152, "__const", base+0x2000, 4, 0)
	id := lc + segSize
	put(id, lcIDDylib)
	put(id+4, idSize)
	put(id+8, 24) // the name's offset
	copy(b[id+24:], name)
	put(foff+0x1000, 0xD65F0FFF) // retab
	put(foff+0x1004, 0xDAC101A9) // pacia
	put(foff+0x2000, 0xDAC101A9) // data that looks like pacia
	return b, mapping{addr: base, size: 0x3000, foff: foff, initp: 5}
}

func words(b []byte, offs ...uint64) []uint32 {
	var out []uint32
	for _, o := range offs {
		out = append(out, binary.LittleEndian.Uint32(b[o:]))
	}
	return out
}

func TestRewritePauthSections(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	if n := rewriteCode(b, m, Options{}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	got := words(b, m.foff+0x1000, m.foff+0x1004, m.foff+0x2000)
	if want := []uint32{insnRet, insnNop, 0xDAC101A9}; !slices.Equal(got, want) {
		t.Errorf("got %#08x, want %#08x", got, want)
	}
	if n := rewriteCode(b, m, Options{}); n != 0 {
		t.Errorf("second pass rewrote %d", n)
	}
}

// A mapping with no image holds the cache's stubs: only a stub's own branch changes.
func TestRewriteStubs(t *testing.T) {
	const foff = 0x4000
	b := make([]byte, foff+0x1000)
	for i, w := range []uint32{
		0xB02CF191, 0x9139A231, stubLoad, stubBranch, // adrp x17; add x17; ldr x16, [x17]; braa x16, x17
		stubBranch,             // the branch's bits alone: data
		0xDAC143F1, 0xD65F0FFF, // xpaci, retab: not a stub's
		stubLoad, 0xD61F0200, // rewritten already
	} {
		binary.LittleEndian.PutUint32(b[foff+0x800+i*4:], w)
	}
	m := mapping{addr: 0x188134000, size: 0x1000, foff: foff, initp: 5}
	want := append([]uint32{}, words(b, foff+0x800, foff+0x804, foff+0x808)...)
	want = append(want, 0xD61F0200, stubBranch, 0xDAC143F1, 0xD65F0FFF, stubLoad, 0xD61F0200)
	check := func(n, wantN int) {
		t.Helper()
		if n != wantN {
			t.Errorf("rewrote %d, want %d", n, wantN)
		}
		var got []uint32
		for i := uint64(0); i < 9; i++ {
			got = append(got, binary.LittleEndian.Uint32(b[foff+0x800+i*4:]))
		}
		if !slices.Equal(got, want) {
			t.Errorf("got %#08x, want %#08x", got, want)
		}
	}
	stubs := slices.Clone(want)
	want[3] = stubBranch
	check(rewriteCode(b, m, Options{}), 0) // a host with PAuth: as it is
	check(rewriteCode(b, m, Options{Ldar: true}), 0)
	want = stubs
	check(rewriteCode(b, m, Options{NoPauth: true}), 1)
	check(rewriteCode(b, m, Options{NoPauth: true}), 0)
}

// XPACI becomes a NOP only with Options.NoPauth; XPACLRI is a hint and stays.
func TestRewriteCodeXpaci(t *testing.T) {
	for _, o := range []Options{{}, {NoPauth: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1000:], 0xDAC143F1) // xpaci x17
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xD50320FF) // xpaclri
		rewriteCode(b, m, o)
		want := []uint32{0xDAC143F1, 0xD50320FF}
		if o.NoPauth {
			want[0] = insnNop
		}
		if got := words(b, m.foff+0x1000, m.foff+0x1004); !slices.Equal(got, want) {
			t.Errorf("NoPauth %v: got %#08x, want %#08x", o.NoPauth, got, want)
		}
	}
}

// The lookup in a method cache, from the assembler: only a host without LSE2 gets the check of
// an address read as 0, and only where every instruction around it is the expected one.
func TestRewriteMethodLookup(t *testing.T) {
	lookup := []uint32{
		0xA8FF25B1, //    ldp  x17, x9, [x13], #-16
		0xEB01013F, //    cmp  x9, x1
		0x54000081, //    b.ne 1f
		0xCA01014A, // 2: eor  x10, x10, x1
		0xCA10014A, //    eor  x10, x10, x16
		0xD61F0220, //    br   x17
		0xB4000089, // 1: cbz  x9, 3f
		0xEB0A01BF, //    cmp  x13, x10
		0x54FFFF02, //    b.hs to the ldp
		0xD503201F, //    nop
		0xD503201F, // 3: the miss
	}
	const eor, next = 3, 6
	with := func(i int, w uint32) []uint32 { l := slices.Clone(lookup); l[i] = w; return l }
	run := func(code []uint32, o Options) ([]uint32, int) {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint64(b[m.foff+32+72+40:], uint64(len(code)*4)) // __text's size
		for i, w := range code {
			binary.LittleEndian.PutUint32(b[m.foff+0x1000+uint64(i)*4:], w)
		}
		n := rewriteCode(b, m, o)
		if again := rewriteCode(b, m, o); again != 0 {
			t.Errorf("second pass rewrote %d", again)
		}
		var got []uint32
		for i := range code {
			got = append(got, binary.LittleEndian.Uint32(b[m.foff+0x1000+uint64(i)*4:]))
		}
		return got, n
	}
	if got, n := run(lookup, Options{NoLse2: true}); n != 1 || !slices.Equal(got, with(eor, 0xB40000F1)) { // cbz x17, 3b
		t.Errorf("rewrote %d: %#08x", n, got)
	}
	for _, c := range []struct {
		name string
		code []uint32
		o    Options
	}{
		{"a host with LSE2", lookup, Options{Ldar: true, NoPauth: true}},
		{"another load", with(0, 0xA9402511), Options{NoLse2: true}},
		{"another compare", with(1, 0xEB02013F), Options{NoLse2: true}},
		{"b.eq", with(2, 0x54000080), Options{NoLse2: true}},
		{"b.ne out of the section", with(2, 0x54001001), Options{NoLse2: true}},
		{"b.ne before the section", with(2, 0x54FFF001), Options{NoLse2: true}},
		{"no cbz x9 there", with(next, 0xB400008A), Options{NoLse2: true}},
		{"the section's start", lookup[eor:], Options{NoLse2: true}},
	} {
		if got, n := run(c.code, c.o); n != 0 || !slices.Equal(got, c.code) {
			t.Errorf("%s: rewrote %d: %#08x", c.name, n, got)
		}
	}
}

// A mapping with an image is rewritten by its sections alone, stubs' bits in its data or not.
func TestRewriteStubsNotInImages(t *testing.T) {
	b, m := pauthImage("/usr/lib/libobjc.A.dylib")
	binary.LittleEndian.PutUint32(b[m.foff+0x2000:], stubLoad)
	binary.LittleEndian.PutUint32(b[m.foff+0x2004:], stubBranch)
	if n := rewriteCode(b, m, Options{NoPauth: true}); n != 2 {
		t.Fatalf("rewrote %d, want 2", n)
	}
	if got := words(b, m.foff+0x2000, m.foff+0x2004); !slices.Equal(got, []uint32{stubLoad, stubBranch}) {
		t.Errorf("data changed: %#08x", got)
	}
}

func TestPlainLdapr(t *testing.T) {
	for _, c := range []struct {
		name     string
		in, want uint32
	}{
		{"ldapr x0, [x1]", 0xF8BFC020, 0xC8DFFC20},
		{"ldapr w5, [x6]", 0xB8BFC0C5, 0x88DFFCC5},
		{"ldaprb w2, [x3]", 0x38BFC062, 0x08DFFC62},
		{"ldaprh w4, [sp]", 0x78BFC3E4, 0x48DFFFE4},
		{"ldapr xzr, [x7]", 0xF8BFC0FF, 0xC8DFFCFF},
		{"ldar x0, [x1]: left", 0xC8DFFC20, 0},
		{"retab: not this one's", 0xD65F0FFF, 0},
	} {
		if got := plainLdapr(c.in); got != c.want {
			t.Errorf("%s: %#08x -> %#08x, want %#08x", c.name, c.in, got, c.want)
		}
	}
}

// LDAPR becomes LDAR only with Options.Ldar.
func TestRewriteCodeLdar(t *testing.T) {
	for _, o := range []Options{{}, {Ldar: true}} {
		b, m := pauthImage("/usr/lib/libobjc.A.dylib")
		binary.LittleEndian.PutUint32(b[m.foff+0x1004:], 0xF8BFC020) // ldapr x0, [x1]
		rewriteCode(b, m, o)
		want := uint32(0xF8BFC020)
		if o.Ldar {
			want = 0xC8DFFC20
		}
		if got := words(b, m.foff+0x1004)[0]; got != want {
			t.Errorf("%+v: %#08x, want %#08x", o, got, want)
		}
	}
}

func TestRewritePauthKeepsCorecrypto(t *testing.T) {
	b, m := pauthImage("/usr/lib/system/libcorecrypto.dylib")
	if n := rewriteCode(b, m, Options{Ldar: true}); n != 0 {
		t.Errorf("rewrote %d in corecrypto, whose FIPS self-test hashes its code", n)
	}
}

// A cache file's header fields are the file's: a mapping table, a mapping or a
// rebase chain past its end is an error naming the file, not a slice-bounds panic
// (or a silently accepted mapping).
func TestMalformedCacheHeader(t *testing.T) {
	build := func(mutate func(b []byte)) []byte {
		b := make([]byte, 0x200)
		copy(b, "dyld_v1  arm64e")
		mutate(b)
		return b
	}
	for _, tc := range []struct {
		name   string
		mutate func(b []byte)
	}{
		{"slide mapping table", func(b []byte) {
			le.PutUint32(b[0x138:], 0x10000)
			le.PutUint32(b[0x13c:], 1)
		}},
		{"plain mapping table", func(b []byte) {
			le.PutUint32(b[0x10:], 0x10000)
			le.PutUint32(b[0x14:], 1)
		}},
		{"mapping out of the file", func(b []byte) {
			le.PutUint32(b[0x10:], 0x40)
			le.PutUint32(b[0x14:], 1)
			le.PutUint64(b[0x40+8:], 0x1000)  // size
			le.PutUint64(b[0x40+16:], 0x1000) // file offset
		}},
		{"slide info out of the file", func(b []byte) {
			le.PutUint32(b[0x138:], 0x40)
			le.PutUint32(b[0x13c:], 1)
			le.PutUint64(b[0x40+24:], 0x2000) // slide info offset
			le.PutUint64(b[0x40+32:], 0x100)  // slide info size
		}},
		{"rebase chain out of the file", func(b []byte) {
			le.PutUint32(b[0x138:], 0x80)
			le.PutUint32(b[0x13c:], 1)
			le.PutUint64(b[0x80+8:], 0x100)   // mapping size
			le.PutUint64(b[0x80+24:], 0x180)  // slide info offset
			le.PutUint64(b[0x80+32:], 0x40)   // slide info size
			le.PutUint32(b[0x180:], 5)        // version
			le.PutUint32(b[0x180+4:], 0x1000) // page size
			le.PutUint32(b[0x180+8:], 1)      // pages
			le.PutUint16(b[0x180+24:], 0x1F8) // a chain entry with 8 bytes...
			le.PutUint64(b[0x1F8:], 1<<52)    // ...whose next is 8 bytes past the file
		}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "dyld_shared_cache_arm64e")
			if err := os.WriteFile(path, build(tc.mutate), 0o644); err != nil {
				t.Fatal(err)
			}
			err := func() (err error) {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("prepareCacheFile panicked: %v", r)
					}
				}()
				return prepareCacheFile(path, Options{}, true)
			}()
			if err == nil {
				t.Fatal("malformed cache accepted")
			}
		})
	}
}

// patchCacheFile is a cache file with the two mappings the patches below live in, and
// the firmware's words at each patch's address; the second mapping is secondSize bytes.
func patchCacheFile(secondSize uint64) []byte {
	b := make([]byte, 0x2000+secondSize)
	copy(b, "dyld_v1  arm64e")
	tbl := uint64(0x40)
	le.PutUint32(b[0x10:], uint32(tbl))
	le.PutUint32(b[0x14:], 2)
	for i, m := range []mapping{
		{addr: 0x10000, size: 0x1000, foff: 0x1000},
		{addr: 0x20000, size: secondSize, foff: 0x2000},
	} {
		p := b[tbl+uint64(i)*32:]
		le.PutUint64(p, m.addr)
		le.PutUint64(p[8:], m.size)
		le.PutUint64(p[16:], m.foff)
	}
	le.PutUint32(b[0x1040:], 0x11111111)
	le.PutUint32(b[0x2040:], 0x22222222)
	if secondSize >= 0x48 {
		le.PutUint32(b[0x2044:], 0x33333333)
	}
	return b
}

func TestApplyCodePatches(t *testing.T) {
	old := activePatches
	activePatches = []codePatch{
		{addr: 0x10040, expect: []uint32{0x11111111}, words: []uint32{0xAAAAAAAA}},
		{addr: 0x20040, expect: []uint32{0x22222222, 0x33333333}, words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}},
	}
	defer func() { activePatches = old }()
	reset := func(uuid string) {
		replaced.Lock()
		replaced.uuid, replaced.words = uuid, map[uint64]uint32{}
		replaced.Unlock()
	}

	reset("")
	b := patchCacheFile(0x48)
	if n, err := applyCodePatches(b); n != 2 || err != nil {
		t.Fatalf("made %d patches, %v, want 2", n, err)
	}
	if got, want := words(b, 0x1040, 0x2040, 0x2044), []uint32{0xAAAAAAAA, 0xBBBBBBBB, 0xCCCCCCCC}; !slices.Equal(got, want) {
		t.Errorf("got %#08x, want %#08x", got, want)
	}
	if n, err := applyCodePatches(b); n != 2 || err != nil {
		t.Errorf("a second run: %d, %v", n, err)
	}

	// A patch that does not fit in the file: the ones before it are not made either, and
	// no word of them is recorded to restore (the next run would find them made already).
	reset("5d2c3c24243038ad87c8de1e45cab89c")
	b = patchCacheFile(0x44)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch past the end of the file was made")
	}
	if got := le.Uint32(b[0x1040:]); got != 0x11111111 {
		t.Errorf("the first patch was made before the second failed: %#08x", got)
	}
	replaced.Lock()
	n := len(replaced.words)
	replaced.Unlock()
	if n != 0 {
		t.Errorf("%d words of a failed run would be restored", n)
	}

	// A patch whose expect is not there: nothing is made.
	reset("")
	b = patchCacheFile(0x48)
	le.PutUint32(b[0x2044:], 0x44444444)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch whose expect is not there was made")
	}
	if got := le.Uint32(b[0x1040:]); got != 0x11111111 {
		t.Errorf("the first patch was made before the second failed: %#08x", got)
	}

	// A patch that knows the replaced code by its digest alone: made where it is that code, left
	// where it is made already, and refused, with the ones before it, where it is other code.
	activePatches = []codePatch{
		{addr: 0x10040, expect: []uint32{0x11111111}, words: []uint32{0xAAAAAAAA}},
		{addr: 0x20040, sum: "044039e6fba2f8009382a5e2da0792ca603f8f397963d58975e179f836b480d2", words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}},
	}
	reset("")
	b = patchCacheFile(0x48)
	for _, run := range []string{"first", "second"} {
		if n, err := applyCodePatches(b); n != 2 || err != nil {
			t.Fatalf("the %s run made %d patches, %v, want 2", run, n, err)
		}
		if got, want := words(b, 0x2040, 0x2044), []uint32{0xBBBBBBBB, 0xCCCCCCCC}; !slices.Equal(got, want) {
			t.Errorf("the %s run: got %#08x, want %#08x", run, got, want)
		}
	}
	b = patchCacheFile(0x48)
	le.PutUint32(b[0x2044:], 0x44444444)
	if _, err := applyCodePatches(b); err == nil {
		t.Fatal("a patch over other code than its digest's was made")
	}
	if got := words(b, 0x1040, 0x2040, 0x2044); !slices.Equal(got, []uint32{0x11111111, 0x22222222, 0x44444444}) {
		t.Errorf("a refused patch left %#08x", got)
	}
	activePatches[1] = codePatch{addr: 0x20040, expect: []uint32{0x22222222, 0x33333333}, words: []uint32{0xBBBBBBBB, 0xCCCCCCCC}}

	// What a cache with a list of its own replaced, for ikernel to put back for a GPU.
	reset("5d2c3c24243038ad87c8de1e45cab89c")
	b = patchCacheFile(0x48)
	if _, err := applyCodePatches(b); err != nil {
		t.Fatal(err)
	}
	replaced.Lock()
	got := replaced.words
	replaced.Unlock()
	want := map[uint64]uint32{0x10040: 0x11111111, 0x20040: 0x22222222, 0x20044: 0x33333333}
	if !maps.Equal(got, want) {
		t.Errorf("restore words %#x, want %#x", got, want)
	}
}

// The list is an iPad's too, and fails on code it was not made for, so a patch known for the
// iPhone's cache alone is left out of every other, and where the cache cannot be told.
func TestPhonePatchesAreTheIPhonesAlone(t *testing.T) {
	old, active := codePatches, activePatches
	defer func() { codePatches, activePatches = old, active }()
	codePatches = []codePatch{{addr: 0x1000}, {addr: 0x2000, phone: true}}
	header := func(id string) []byte {
		uuid, err := hex.DecodeString(id)
		if err != nil {
			t.Fatal(err)
		}
		b := make([]byte, 0x100)
		copy(b[0x58:], uuid)
		return b
	}
	for _, c := range []struct {
		name string
		main []byte // nil: no main file
		want int
	}{
		{"iPhone", header(phoneCacheUUID), 2},
		{"another", header(strings.Repeat("ab", 16)), 1},
		{"truncated", header(phoneCacheUUID)[:0x60], 1},
		{"missing", nil, 1},
	} {
		dir := t.TempDir()
		if c.main != nil {
			if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), c.main, 0o644); err != nil {
				t.Fatal(err)
			}
		}
		selectCodePatches(dir)
		if len(activePatches) != c.want || activePatches[0].addr != 0x1000 {
			t.Errorf("%s: patches %v, want %d", c.name, activePatches, c.want)
		}
	}
}

func TestMacIconIndexUpgrade(t *testing.T) {
	old := activePatches
	defer func() { activePatches = old }()
	root := t.TempDir()
	write := func(rel string, data []byte) {
		t.Helper()
		p := filepath.Join(root, rel)
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, data, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	write("System/Library/CoreServices/SystemVersion.plist", []byte(`<plist version="1.0"><dict><key>ProductName</key><string>macOS</string></dict></plist>`))
	const stamp = "System/Library/Caches/idroid/cache-patches.version"
	const cache = "System/Library/dyld/dyld_shared_cache_arm64e"
	write(stamp, []byte("mac-4\n"))
	header := make([]byte, 0x2000)
	write(cache, header)
	const icons = "private/var/folders/ab/user/C/com.apple.iconservices/"
	const store = "Library/Caches/com.apple.iconservices.store/kept.isdata"
	write(icons+"store.index", []byte("stale"))
	write(icons+"__cache_info__", []byte("kept"))
	write(store, []byte("kept"))
	if err := refreshMacCachePatches(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, icons+"store.index")); err != nil {
		t.Fatalf("unrelated cache lost its index: %v", err)
	}

	// The matching cache may already be patched by cache -patch-only.
	write(stamp, []byte("mac-4\n"))
	uuid, _ := hex.DecodeString("c208f2eb29b03d9eba5645fd90e37b16")
	copy(header, "dyld_v1  arm64e")
	copy(header[0x58:], uuid)
	le.PutUint32(header[0x10:], 0x100)
	le.PutUint32(header[0x14:], 1)
	le.PutUint64(header[0x100:], macNativeGlyphAddr&^0xfff)
	le.PutUint64(header[0x108:], 0x1000)
	le.PutUint64(header[0x110:], 0x1000)
	le.PutUint32(header[0x1000+(macNativeGlyphAddr&0xfff):], 0x5280001A)
	write(cache, header)
	if err := refreshMacCachePatches(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, icons+"store.index")); !os.IsNotExist(err) {
		t.Fatalf("stale index still present: %v", err)
	}
	write(icons+"store.index", []byte("kept"))
	if err := refreshMacCachePatches(root); err != nil {
		t.Fatal(err)
	}
	for _, rel := range []string{icons + "store.index", icons + "__cache_info__", store} {
		if got, err := os.ReadFile(filepath.Join(root, rel)); err != nil || string(got) != "kept" {
			t.Errorf("lost %s after second boot: %q, %v", rel, got, err)
		}
	}
}

func TestMacCodePatchesAppliedAndNotRestored(t *testing.T) {
	old := activePatches
	defer func() {
		activePatches = old
		replaced.Lock()
		replaced.uuid, replaced.words = "", map[uint64]uint32{}
		replaced.Unlock()
	}()

	dir := t.TempDir()
	const macUUID = "c208f2eb29b03d9eba5645fd90e37b16"
	uuidBytes, err := hex.DecodeString(macUUID)
	if err != nil {
		t.Fatal(err)
	}
	b := make([]byte, 0x2000)
	copy(b, "dyld_v1  arm64e")
	copy(b[0x58:], uuidBytes)
	const tbl = 0x100
	le.PutUint32(b[0x10:], tbl)
	le.PutUint32(b[0x14:], 1)
	const mapAddr = 0x181E8C000
	const mapOff = 0x1000
	le.PutUint64(b[tbl:], mapAddr)
	le.PutUint64(b[tbl+8:], 0x1000)
	le.PutUint64(b[tbl+16:], mapOff)
	patchOff := uint64(mapOff + (macCodePatches[0].addr - mapAddr))
	le.PutUint32(b[patchOff:], macCodePatches[0].expect[0])

	cachePath := filepath.Join(dir, "dyld_shared_cache_arm64e")
	if err := os.WriteFile(cachePath, b, 0o555); err != nil {
		t.Fatal(err)
	}

	// Patch a sealed (0555) cache twice: word is patched, mode stays 0555, no restore files.
	for i := 0; i < 2; i++ {
		if err := patchCache(dir); err != nil {
			t.Fatalf("pass %d: patchCache: %v", i+1, err)
		}
	}
	gotBytes, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	if got := le.Uint32(gotBytes[patchOff:]); got != macCodePatches[0].words[0] {
		t.Fatalf("patched word = %#08x, want %#08x", got, macCodePatches[0].words[0])
	}
	st, err := os.Stat(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	if st.Mode().Perm() != 0o555 {
		t.Fatalf("sealed mode = %#o, want 0555", st.Mode().Perm())
	}
	for _, rf := range []string{restoreFile, appsRestoreFile} {
		if _, err := os.Stat(filepath.Join(dir, rf)); err == nil {
			t.Fatalf("macOS cache unexpectedly wrote %s", rf)
		}
	}

	// Defense in depth: even if a stray idroid-restore exists with macUUID, saveAppsRestore
	// must neither panic nor write idroid-restore-apps.
	if err := os.WriteFile(filepath.Join(dir, restoreFile), []byte("uuid "+macUUID+"\n181e8c00c 39556108\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := saveAppsRestore(dir); err != nil {
		t.Fatalf("saveAppsRestore: %v", err)
	}
	if _, err := os.Stat(filepath.Join(dir, appsRestoreFile)); err == nil {
		t.Fatal("saveAppsRestore wrote apps restore file for non-GPU-restorable macOS cache")
	}
}

func TestPhoneAndPadDisplayPatches(t *testing.T) {
	old := activePatches
	defer func() { activePatches = old }()
	dir := t.TempDir()
	const unknown = "00000000000000000000000000000000"
	for _, uuid := range []string{phoneCacheUUID, padCacheUUID, unknown} {
		header := make([]byte, 0x68)
		id, err := hex.DecodeString(uuid)
		if err != nil {
			t.Fatal(err)
		}
		copy(header[0x58:], id)
		if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), header, 0644); err != nil {
			t.Fatal(err)
		}
		selectCodePatches(dir)
		if found := slices.ContainsFunc(activePatches, func(p codePatch) bool { return p.addr == 0x1A88B49DC }); found != (uuid != unknown) {
			t.Errorf("cache %s selected snapshot gamut patch: %t", uuid, found)
		}
		for _, addr := range []uint64{0x18BFF7CAC, 0x18C07A738, 0x227045778, 0x2270457B8, 0x1C5B15168, layeredIconPC} {
			found := slices.ContainsFunc(activePatches, func(p codePatch) bool { return p.addr == addr })
			if found != (uuid == phoneCacheUUID) {
				t.Errorf("cache %s selected patch %#x: %t", uuid, addr, found)
			}
		}
	}
}

func TestCPUOverlay(t *testing.T) {
	dir := t.TempDir()
	main := filepath.Join(dir, "dyld_shared_cache_arm64e")
	path := filepath.Join(dir, cpuFile)
	apps := filepath.Join(dir, cpuAppsFile)
	write := func(name string, b []byte) {
		t.Helper()
		if err := os.WriteFile(name, b, 0600); err != nil {
			t.Fatal(err)
		}
	}
	header := make([]byte, 0x100)
	write(main, header)
	if err := saveCPUOverlay(dir); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("overlay for an unknown UUID")
	}
	if _, err := os.Stat(apps); !os.IsNotExist(err) {
		t.Fatal("app overlay for an unknown UUID")
	}

	id, _ := hex.DecodeString(phoneCacheUUID)
	copy(header[0x58:], id)
	write(main, header)
	b := patchCacheFile(0x48)
	le.PutUint32(b[0x40+28:], 5)
	sum := sha256.Sum256(b[0x1040:0x1044])
	old, active := codePatches, activePatches
	defer func() { codePatches, activePatches = old, active }()
	codePatches = []codePatch{
		{cpuSubcache: ".36", addr: 0x10040, sum: hex.EncodeToString(sum[:]), words: []uint32{0x11110000}},
		{cpuSubcache: ".17", padCPU: true, addr: 0x30040, sum: hex.EncodeToString(sum[:]), words: []uint32{0x22220000}},
		{cpuSubcache: ".28", cpuApp: true, addr: 0x40040, sum: hex.EncodeToString(sum[:]), words: []uint32{0x33330000}},
		{cpuSubcache: ".36", always: true, padCPU: true, addr: 0x10040, sum: hex.EncodeToString(sum[:]), words: []uint32{0x44440000}},
		{cpuSubcache: ".44", always: true, addr: 0x50040, sum: hex.EncodeToString(sum[:]), words: []uint32{0x55550000}},
	}
	activePatches = codePatches
	unchanged := slices.Clone(b)
	if _, err := applyCodePatches(b); err != nil || !bytes.Equal(b, unchanged) {
		t.Fatal("CPU-only change reached the shared cache")
	}
	write(main+".36", b)
	le.PutUint64(unchanged[0x40:], 0x50000)
	write(main+".44", unchanged)
	le.PutUint64(unchanged[0x40:], 0x40000)
	write(main+".28", unchanged)
	le.PutUint64(unchanged[0x40:], 0x30000)
	b = slices.Clone(unchanged)
	b[0x1040]++
	write(main+".17", b)
	if saveCPUOverlay(dir) == nil {
		t.Fatal("accepted different code")
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("part of an overlay was published")
	}
	write(main+".17", unchanged)
	for range 2 {
		if err := saveCPUOverlay(dir); err != nil {
			t.Fatal(err)
		}
		got, err := os.ReadFile(path)
		if err != nil || string(got) != "uuid "+phoneCacheUUID+"\n10040 11110000\n30040 22220000\nend\n" {
			t.Fatalf("bad CPU file %q, %v", got, err)
		}
		got, err = os.ReadFile(apps)
		if err != nil || string(got) != "uuid "+phoneCacheUUID+"\n40040 33330000\nend\n" {
			t.Fatalf("bad CPU app file %q, %v", got, err)
		}
		got, err = os.ReadFile(filepath.Join(dir, alwaysFile))
		if err != nil || string(got) != "uuid "+phoneCacheUUID+"\n10040 44440000\n50040 55550000\nend\n" {
			t.Fatalf("bad always file %q, %v", got, err)
		}
	}
	write(main+".17", b)
	if saveCPUOverlay(dir) == nil {
		t.Fatal("accepted changed code after an update")
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("stale CPU overlay remains")
	}
	write(main+".17", unchanged)
	le.PutUint64(b[0x40:], 0x40000)
	write(main+".28", b)
	if saveCPUOverlay(dir) == nil {
		t.Fatal("accepted changed app code")
	}
	if _, err := os.Stat(apps); !os.IsNotExist(err) {
		t.Fatal("stale CPU app overlay remains")
	}
	// A phone-only always patch must be checked on updates, but never on the pad.
	le.PutUint64(b[0x40:], 0x50000)
	write(main+".44", b)
	if saveCPUFile(main, dir, phoneCacheUUID, alwaysFile) == nil {
		t.Fatal("accepted changed phone-only code")
	}
	if _, err := os.Stat(filepath.Join(dir, alwaysFile)); !os.IsNotExist(err) {
		t.Fatal("stale always overlay remains")
	}
	id, _ = hex.DecodeString(padCacheUUID)
	copy(header[0x58:], id)
	write(main, header)
	if err := saveCPUOverlay(dir); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(path); err != nil || string(got) != "uuid "+padCacheUUID+"\n30040 22220000\nend\n" {
		t.Fatalf("pad must only get shared targets: %q, %v", got, err)
	}
	if _, err := os.Stat(apps); !os.IsNotExist(err) {
		t.Fatal("app overlay written for pad UUID")
	}
	if got, err := os.ReadFile(filepath.Join(dir, alwaysFile)); err != nil || string(got) != "uuid "+padCacheUUID+"\n10040 44440000\nend\n" {
		t.Fatalf("pad must get the always patches verified for it: %q, %v", got, err)
	}
	le.PutUint64(b[0x40:], 0x30000)
	write(main+".17", b)
	if saveCPUOverlay(dir) == nil {
		t.Fatal("accepted changed pad code after an update")
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("stale pad CPU overlay remains")
	}
}

// Each overlay file must fit within ikernel's apply_cache_words limit (64 words, 4 KiB)
// and have no duplicate target addresses.
func TestOverlayWordLimits(t *testing.T) {
	const maxOverlayWords = 64
	seen := map[string]map[uint64]bool{}
	for _, p := range codePatches {
		if p.cpuSubcache == "" {
			continue
		}
		file := overlayFile(p)
		if seen[file] == nil {
			seen[file] = map[uint64]bool{}
		}
		for i := range p.words {
			a := p.addr + 4*uint64(i)
			if seen[file][a] {
				t.Errorf("%s: duplicate patch word at %#x", file, a)
			}
			seen[file][a] = true
		}
	}
	for file, addrs := range seen {
		if len(addrs) > maxOverlayWords {
			t.Errorf("%s has %d words, exceeds ikernel's %d-word overlay limit", file, len(addrs), maxOverlayWords)
		}
	}
}

// PACGA becomes the UDF that names its registers only with Options.SoftPacga.
func TestRewriteCodeSoftPacga(t *testing.T) {
	for _, c := range []struct{ insn, udf uint32 }{
		{0x9AC23020, 0x8820}, // pacga x0, x1, x2
		{0x9AD133FE, 0xC7FE}, // pacga x30, xzr, x17
		{0x9ADF3020, 0xFC20}, // pacga x0, x1, sp
	} {
		for _, o := range []Options{{}, {SoftPacga: true}} {
			b, m := pauthImage("/usr/lib/libobjc.A.dylib")
			off := m.foff + 0x1000
			binary.LittleEndian.PutUint32(b[off:], c.insn)
			want := c.insn
			if o.SoftPacga {
				want = c.udf
			}
			rewriteCode(b, m, o)
			if got := binary.LittleEndian.Uint32(b[off:]); got != want {
				t.Errorf("%+v: %#08x became %#08x, want %#08x", o, c.insn, got, want)
			}
		}
	}
}

func TestCoresDiffer(t *testing.T) {
	const a, b = 0xd4d45480 << 32, 0xee31d2fc << 32
	for _, c := range []struct {
		name   string
		cores  []coreCode
		differ bool
		is     string
	}{
		{"nothing known", nil, false, ""},
		{"one answer, cpu 2 to 6 not asked", []coreCode{{0, a, false}, {1, a, false}, {7, a, false}}, false, "cpu 0-1 d4d45480, cpu 7 d4d45480"},
		{"all trap", []coreCode{{0, 0, true}, {1, 0, true}}, false, "cpu 0-1 traps"},
		{"two core types", []coreCode{{0, a, false}, {1, a, false}, {2, b, false}}, true, "cpu 0-1 d4d45480, cpu 2 ee31d2fc"},
		{"a code of 0 and a trap", []coreCode{{0, 0, false}, {1, 0, true}}, true, "cpu 0 00000000, cpu 1 traps"},
	} {
		if got := coresDiffer(c.cores); got != c.differ {
			t.Errorf("%s: %v, want %v", c.name, got, c.differ)
		}
		if got := describeCores(c.cores); got != c.is {
			t.Errorf("%s: %q, want %q", c.name, got, c.is)
		}
	}
}

// Every core this test may use answers, one way or the other (on an arm64 Linux or Android).
func TestPacgaByCore(t *testing.T) {
	cores := pacgaByCore()
	t.Logf("PACGA: %q", describeCores(cores))
	if want := runtime.GOARCH == "arm64" && runtime.GOOS != "darwin"; want != (len(cores) > 0) {
		t.Errorf("%d cores answered on %s/%s", len(cores), runtime.GOOS, runtime.GOARCH)
	}
}

// Where the cores do not agree on PACGA, a cache that has it is rewritten before a boot, once, in
// the images that have it, and nothing else is looked at. Where they agree it stays.
func TestRefreshSoftPacga(t *testing.T) {
	const pacgaInsn, udfInsn = 0x9AC23020, 0x8820
	agree := func() []coreCode { return []coreCode{{0, 1 << 32, false}, {1, 1 << 32, false}} }
	differ := func() []coreCode { return []coreCode{{0, 1 << 32, false}, {1, 2 << 32, false}} }
	root := t.TempDir()
	dir := filepath.Join(root, "private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	// Without a cache there is nothing to do, and no stamp: the install to come makes it so.
	stamp := filepath.Join(root, "System/Library/Caches/idroid/soft-pacga.version")
	if err := refreshSoftPacga(root, differ); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(stamp); !os.IsNotExist(err) {
		t.Fatalf("stamped without a cache: %v", err)
	}
	// The main file's image table has both images; each is in a file of its own.
	put := func(b []byte, off int, v uint32) { binary.LittleEndian.PutUint32(b[off:], v) }
	file := func(name, image string) []byte {
		b, m := pauthImage(image)
		copy(b, "dyld_v1  arm64e")
		put(b, 0x10, 0x200) // mappingOffset, mappingCount
		put(b, 0x14, 1)
		binary.LittleEndian.PutUint64(b[0x200:], m.addr)
		binary.LittleEndian.PutUint64(b[0x208:], m.size)
		binary.LittleEndian.PutUint64(b[0x210:], m.foff)
		put(b, 0x218, 5)
		put(b, 0x21C, 5)
		put(b, int(m.foff)+0x1000, pacgaInsn)
		put(b, int(m.foff)+0x2000, pacgaInsn) // data
		if err := os.WriteFile(filepath.Join(dir, name), b, 0o644); err != nil {
			t.Fatal(err)
		}
		return b
	}
	main := file("dyld_shared_cache_arm64e", "/usr/lib/libother.dylib")
	_, m := pauthImage("")
	put(main, 0x1C0, 0x300) // imagesOffset, imagesCount
	put(main, 0x1C4, 2)
	const other = 0x100000000
	binary.LittleEndian.PutUint64(main[0x300:], m.addr+other)
	put(main, 0x318, 0x400)
	copy(main[0x400:], "/usr/lib/libother.dylib\x00")
	binary.LittleEndian.PutUint64(main[0x320:], m.addr)
	put(main, 0x338, 0x440)
	copy(main[0x440:], pacgaImages[0]+"\x00")
	binary.LittleEndian.PutUint64(main[0x200:], m.addr+other)
	if err := os.WriteFile(filepath.Join(dir, "dyld_shared_cache_arm64e"), main, 0o644); err != nil {
		t.Fatal(err)
	}
	file("dyld_shared_cache_arm64e.01", pacgaImages[0])

	at := func(name string, off uint64) uint32 {
		b, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			t.Fatal(err)
		}
		return binary.LittleEndian.Uint32(b[m.foff+off:])
	}
	for _, cores := range []func() []coreCode{agree, func() []coreCode { return nil }} {
		if err := refreshSoftPacga(root, cores); err != nil {
			t.Fatal(err)
		}
		if got := at("dyld_shared_cache_arm64e.01", 0x1000); got != pacgaInsn {
			t.Errorf("libobjc's PACGA is %#08x though no cores differ", got)
		}
		if _, err := os.Stat(stamp); !os.IsNotExist(err) {
			t.Errorf("stamped though no cores differ: %v", err)
		}
	}
	if err := refreshSoftPacga(root, differ); err != nil {
		t.Fatal(err)
	}
	if got := at("dyld_shared_cache_arm64e.01", 0x1000); got != udfInsn {
		t.Errorf("libobjc's PACGA is %#08x, want %#08x", got, udfInsn)
	}
	if got := at("dyld_shared_cache_arm64e.01", 0x2000); got != pacgaInsn {
		t.Errorf("libobjc's data changed: %#08x", got)
	}
	if got := at("dyld_shared_cache_arm64e", 0x1000); got != pacgaInsn {
		t.Errorf("an image not listed changed: %#08x", got)
	}
	if b, err := os.ReadFile(stamp); err != nil || string(b) != softPacgaVersion {
		t.Fatalf("stamp %q, %v", b, err)
	}
	// Stamped: not done again.
	file("dyld_shared_cache_arm64e.01", pacgaImages[0])
	if err := refreshSoftPacga(root, differ); err != nil {
		t.Fatal(err)
	}
	if got := at("dyld_shared_cache_arm64e.01", 0x1000); got != pacgaInsn {
		t.Errorf("done again though stamped: %#08x", got)
	}
}
