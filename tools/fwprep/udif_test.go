// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"compress/zlib"
	"crypto/rand"
	"encoding/binary"
	"io"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
	"github.com/blacktop/lzfse-cgo"
	"github.com/ulikunitz/xz"
)

// Each of hdiutil's UDIF formats, made from one APFS folder, reads back as that folder. Only
// on a Mac, where hdiutil makes them.
func TestUDIFFormats(t *testing.T) {
	if _, err := exec.LookPath("hdiutil"); err != nil {
		t.Skip("no hdiutil")
	}
	dir := t.TempDir()
	src := filepath.Join(dir, "src")
	big := make([]byte, 3<<20) // spans several chunks
	rand.Read(big[:1<<20])     // and some of it does not compress
	files := map[string][]byte{
		"hello.txt":       []byte("hello, disk image\n"),
		"App.app/big.bin": big,
		"App.app/empty":   nil,
	}
	for name, data := range files {
		p := filepath.Join(src, name)
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, data, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for _, format := range []string{"UDRO", "UDCO", "UDZO", "UDBZ", "ULFO", "ULMO"} {
		t.Run(format, func(t *testing.T) {
			dmg := filepath.Join(dir, format+".dmg")
			out, err := exec.Command("hdiutil", "create", "-quiet", "-fs", "APFS", "-volname", "Test",
				"-srcfolder", src, "-format", format, dmg).CombinedOutput()
			if err != nil {
				t.Skipf("hdiutil create: %v: %s", err, out)
			}
			img, err := openImage(dmg)
			if err != nil {
				t.Fatal(err)
			}
			defer img.Close()
			dest := filepath.Join(dir, format)
			if err := extract(img, "", dest, extractOptions{}, func(int64, int64) {}); err != nil {
				t.Fatal(err)
			}
			for name, want := range files {
				got, err := os.ReadFile(filepath.Join(dest, name))
				if err != nil {
					t.Fatal(err)
				}
				if !bytes.Equal(got, want) {
					t.Fatalf("%s: %d bytes differ from the %d written", name, len(got), len(want))
				}
			}
		})
	}
}

func TestADC(t *testing.T) {
	// "ab" as a literal, then a short match of 4 at distance 2 (overlapping), then a long
	// match of 4 at distance 6.
	in := []byte{0x81, 'a', 'b', 0x04, 0x01, 0x40, 0x00, 0x05}
	out := make([]byte, 10)
	if err := adcDecode(in, out); err != nil {
		t.Fatal(err)
	}
	if string(out) != "abababab"+"ab" {
		t.Fatalf("got %q", out)
	}

	// Complete literal followed by EOF before len(out) is filled must fail.
	if err := adcDecode([]byte{0x81, 'a', 'b'}, make([]byte, 4)); err == nil {
		t.Fatal("accepted incomplete ADC stream")
	}
	// Trailing input after filling out must fail.
	if err := adcDecode([]byte{0x81, 'a', 'b', 0x80, 'c'}, make([]byte, 2)); err == nil {
		t.Fatal("accepted ADC stream with trailing input")
	}
	// Truncated literal, truncated matches, and out-of-range back-reference must fail.
	for _, bad := range [][]byte{
		{0x82, 'a', 'b'},       // literal past input end
		{0x40, 0x00},           // long match cut short
		{0x04},                 // short match cut short
		{0x80, 'a', 0x04, 0x05}, // match before output start
	} {
		if err := adcDecode(bad, make([]byte, 4)); err == nil {
			t.Errorf("accepted malformed ADC %x", bad)
		}
	}
}

type synthChunk struct {
	kind    uint32
	sector  uint64
	sectors uint64
	payload []byte
	length  *uint64 // optional override for malformed-length tests
	offset  *uint64 // optional override for out-of-bounds offset tests
}

// buildSyntheticUDIF packs chunks into a minimal valid UDIF byte image (data fork + XML
// property list + 512-byte koly trailer). Runs on every platform without hdiutil.
func buildSyntheticUDIF(t *testing.T, chunks []synthChunk) []byte {
	t.Helper()
	var data bytes.Buffer
	mish := make([]byte, udifMishHead+(len(chunks)+1)*udifChunkLen)
	be := binary.BigEndian
	copy(mish[:4], "mish")
	be.PutUint32(mish[200:], uint32(len(chunks)+1))
	for i, ch := range chunks {
		be.PutUint64(mish[16:], max(be.Uint64(mish[16:]), ch.sector+ch.sectors))
		off := uint64(data.Len())
		if ch.offset != nil {
			off = *ch.offset
		} else if len(ch.payload) > 0 {
			data.Write(ch.payload)
		}
		length := uint64(len(ch.payload))
		if ch.length != nil {
			length = *ch.length
		}
		c := mish[udifMishHead+i*udifChunkLen:]
		be.PutUint32(c[0:], ch.kind)
		be.PutUint64(c[8:], ch.sector)
		be.PutUint64(c[16:], ch.sectors)
		be.PutUint64(c[24:], off)
		be.PutUint64(c[32:], length)
	}
	end := mish[udifMishHead+len(chunks)*udifChunkLen:]
	be.PutUint32(end[0:], udifEnd)

	doc := map[string]any{
		"resource-fork": map[string]any{
			"blkx": []any{map[string]any{"Data": mish}},
		},
	}
	xmlBytes, err := plist.Marshal(doc, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	xmlOff := uint64(data.Len())
	data.Write(xmlBytes)

	koly := make([]byte, udifSector)
	copy(koly[:4], "koly")
	be.PutUint64(koly[216:], xmlOff)
	be.PutUint64(koly[224:], uint64(len(xmlBytes)))
	data.Write(koly)
	return data.Bytes()
}

func compressZlib(t *testing.T, in []byte) []byte {
	t.Helper()
	var buf bytes.Buffer
	w := zlib.NewWriter(&buf)
	if _, err := w.Write(in); err != nil {
		t.Fatal(err)
	}
	if err := w.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func compressXZ(t *testing.T, in []byte) []byte {
	t.Helper()
	var buf bytes.Buffer
	w, err := xz.NewWriter(&buf)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := w.Write(in); err != nil {
		t.Fatal(err)
	}
	if err := w.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

// encodeADCLiterals encodes data as a valid sequence of ADC literal runs (max 128 bytes each).
func encodeADCLiterals(in []byte) []byte {
	var out []byte
	for len(in) > 0 {
		n := min(len(in), 128)
		out = append(out, byte(0x80|(n-1)))
		out = append(out, in[:n]...)
		in = in[n:]
	}
	return out
}

func TestUDIFSynthetic(t *testing.T) {
	// Disk layout (10 sectors = 5120 bytes):
	//   sector 0: raw (protective MBR placeholder)
	//   sector 1: zlib (GPT header pointing at partition table at LBA 2)
	//   sector 2: ADC (GPT partition entry pointing at APFS partition LBA 4..9)
	//   sector 3: hole (reads as zeros)
	//   sector 4: LZFSE (APFS superblock with NXSB magic at offset 32)
	//   sector 5: zero run
	//   sector 6: ignore run
	//   sector 7: XZ/LZMA chunk
	//   sector 8..9: raw run
	sec := func(fill byte) []byte { return bytes.Repeat([]byte{fill}, udifSector) }

	s0 := sec(0x11)
	s1 := make([]byte, udifSector)
	copy(s1[:8], "EFI PART")
	binary.LittleEndian.PutUint64(s1[72:], 2)   // partition table LBA
	binary.LittleEndian.PutUint32(s1[80:], 4)   // entry count
	binary.LittleEndian.PutUint32(s1[84:], 128) // entry size

	s2 := make([]byte, udifSector)
	copy(s2[:16], apfsGUID)
	binary.LittleEndian.PutUint64(s2[32:], 4) // first LBA
	binary.LittleEndian.PutUint64(s2[40:], 9) // last LBA

	s4 := sec(0x44)
	copy(s4[32:36], "NXSB")
	lzfsePayload := lzfse.EncodeBuffer(s4)
	s7 := sec(0x77)
	s89 := append(sec(0x88), sec(0x99)...)

	dmg := buildSyntheticUDIF(t, []synthChunk{
		{kind: udifRaw, sector: 0, sectors: 1, payload: s0},
		{kind: udifZlib, sector: 1, sectors: 1, payload: compressZlib(t, s1)},
		{kind: udifADC, sector: 2, sectors: 1, payload: encodeADCLiterals(s2)},
		{kind: udifLZFSE, sector: 4, sectors: 1, payload: lzfsePayload},
		{kind: udifZero, sector: 5, sectors: 1},
		{kind: udifIgnore, sector: 6, sectors: 1},
		{kind: udifLZMA, sector: 7, sectors: 1, payload: compressXZ(t, s7)},
		{kind: udifRaw, sector: 8, sectors: 2, payload: s89},
	})

	r := bytes.NewReader(dmg)
	if !isUDIF(r, int64(len(dmg))) {
		t.Fatal("isUDIF returned false for valid synthetic image")
	}
	d, err := openUDIF(r, int64(len(dmg)))
	if err != nil {
		t.Fatal(err)
	}
	if d.Size() != 10*udifSector {
		t.Fatalf("size = %d, want %d", d.Size(), 10*udifSector)
	}

	var want bytes.Buffer
	want.Write(s0)
	want.Write(s1)
	want.Write(s2)
	want.Write(make([]byte, udifSector)) // hole at sector 3
	want.Write(s4)
	want.Write(make([]byte, udifSector)) // zero at sector 5
	want.Write(make([]byte, udifSector)) // ignore at sector 6
	want.Write(s7)
	want.Write(s89)

	// Read across chunk boundaries with an unaligned window.
	got := make([]byte, want.Len())
	if _, err := d.ReadAt(got[:1300], 0); err != nil {
		t.Fatal(err)
	}
	if _, err := d.ReadAt(got[1300:], 1300); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, want.Bytes()) {
		t.Fatal("synthetic UDIF read mismatch")
	}
	if _, err := d.ReadAt(make([]byte, 4), -1); err == nil {
		t.Fatal("accepted negative ReadAt offset")
	}

	// Verify GPT APFS partition lookup.
	part, size, err := apfsPartition(d, d.Size())
	if err != nil {
		t.Fatal(err)
	}
	if size != 6*udifSector {
		t.Fatalf("APFS partition size = %d, want %d", size, 6*udifSector)
	}
	magic := make([]byte, 4)
	if _, err := part.ReadAt(magic, 32); err != nil || string(magic) != "NXSB" {
		t.Fatalf("partition magic = %q, err = %v", magic, err)
	}
}

// virtualRawUDIF backs a multi-GiB raw run plus XML plist and koly trailer without
// allocating gigabytes of memory.
type virtualRawUDIF struct {
	rawLen  int64
	trailer []byte // XML plist + koly trailer, positioned right after rawLen
}

func (v *virtualRawUDIF) ReadAt(p []byte, off int64) (int, error) {
	total := v.rawLen + int64(len(v.trailer))
	if off < 0 || off >= total {
		return 0, io.EOF
	}
	n := 0
	for n < len(p) {
		pos := off + int64(n)
		if pos >= total {
			return n, io.EOF
		}
		if pos < v.rawLen {
			p[n] = byte((pos / udifSector) ^ (pos % udifSector))
			n++
		} else {
			k := copy(p[n:], v.trailer[pos-v.rawLen:])
			n += k
		}
	}
	return n, nil
}

func TestUDIFLargeRawAndZeroRunsDoNotMaterialize(t *testing.T) {
	const rawSectors = 4 << 20  // 2 GiB raw run
	const zeroSectors = 4 << 20 // 2 GiB zero run
	const rawBytes = rawSectors * udifSector

	mish := make([]byte, udifMishHead+3*udifChunkLen)
	be := binary.BigEndian
	copy(mish[:4], "mish")
	be.PutUint32(mish[200:], 3)
	// Chunk 0: 2 GiB raw run at sector 0.
	c0 := mish[udifMishHead:]
	be.PutUint32(c0[0:], udifRaw)
	be.PutUint64(c0[8:], 0)
	be.PutUint64(c0[16:], rawSectors)
	be.PutUint64(c0[24:], 0)
	be.PutUint64(c0[32:], rawBytes)
	// Chunk 1: 2 GiB zero run right after.
	c1 := mish[udifMishHead+udifChunkLen:]
	be.PutUint32(c1[0:], udifZero)
	be.PutUint64(c1[8:], rawSectors)
	be.PutUint64(c1[16:], zeroSectors)
	// Chunk 2: terminator.
	be.PutUint32(mish[udifMishHead+2*udifChunkLen:], udifEnd)

	doc := map[string]any{
		"resource-fork": map[string]any{
			"blkx": []any{map[string]any{"Data": mish}},
		},
	}
	xmlBytes, err := plist.Marshal(doc, plist.XMLFormat)
	if err != nil {
		t.Fatal(err)
	}
	koly := make([]byte, udifSector)
	copy(koly[:4], "koly")
	be.PutUint64(koly[216:], rawBytes)
	be.PutUint64(koly[224:], uint64(len(xmlBytes)))

	src := &virtualRawUDIF{rawLen: rawBytes, trailer: append(xmlBytes, koly...)}
	d, err := openUDIF(src, rawBytes+int64(len(src.trailer)))
	if err != nil {
		t.Fatal(err)
	}
	if d.Size() != (rawSectors+zeroSectors)*udifSector {
		t.Fatalf("size = %d", d.Size())
	}

	// Read small slices at start, middle, and boundary into the 2 GiB zero run.
	for _, off := range []int64{0, 1 << 30, rawBytes - 16} {
		buf := make([]byte, 32)
		for i := range buf {
			buf[i] = 0xAA
		}
		if _, err := d.ReadAt(buf, off); err != nil {
			t.Fatalf("ReadAt(%d): %v", off, err)
		}
		for i := range buf {
			pos := off + int64(i)
			var want byte
			if pos < rawBytes {
				want = byte((pos / udifSector) ^ (pos % udifSector))
			}
			if buf[i] != want {
				t.Fatalf("offset %d: got %#x, want %#x", pos, buf[i], want)
			}
		}
	}
	if d.cache.bytes != 0 {
		t.Fatalf("raw/zero reads cached %d bytes, want 0", d.cache.bytes)
	}
}

func TestUDIFCacheBudget(t *testing.T) {
	c := newUDIFCache(1024)
	c.add(1, make([]byte, 600))
	c.add(2, make([]byte, 400))
	if c.bytes != 1000 {
		t.Fatalf("bytes = %d, want 1000", c.bytes)
	}
	if _, ok := c.get(1); !ok { // promote 1 so 2 becomes oldest
		t.Fatal("missing key 1")
	}
	c.add(3, make([]byte, 400))
	if c.bytes > 1024 {
		t.Fatalf("cache exceeded budget: %d > 1024", c.bytes)
	}
	if _, ok := c.get(2); ok {
		t.Fatal("key 2 was not evicted")
	}
	if _, ok := c.get(1); !ok {
		t.Fatal("key 1 was evicted despite recent use")
	}
	// Oversized entry must not be stored or evict existing entries.
	c.add(4, make([]byte, 2048))
	if _, ok := c.get(4); ok {
		t.Fatal("oversized entry was cached")
	}
}

func TestUDIFRejectsTruncatedAndCorruptChunks(t *testing.T) {
	// Short raw run must be rejected both by udifDecode and openUDIF.
	if err := udifDecode(udifRaw, make([]byte, 100), make([]byte, udifSector)); err == nil {
		t.Fatal("udifDecode accepted short raw chunk")
	}
	shortLen := uint64(udifSector - 1)
	shortRawDMG := buildSyntheticUDIF(t, []synthChunk{
		{kind: udifRaw, sector: 0, sectors: 1, payload: make([]byte, udifSector), length: &shortLen},
	})
	if _, err := openUDIF(bytes.NewReader(shortRawDMG), int64(len(shortRawDMG))); err == nil {
		t.Fatal("openUDIF accepted short raw chunk")
	}

	// Zlib chunk with a corrupted Adler-32 checksum must fail even though all output bytes decode.
	plain := bytes.Repeat([]byte("A"), udifSector)
	badZlib := compressZlib(t, plain)
	badZlib[len(badZlib)-1] ^= 0xFF
	if err := udifDecode(udifZlib, badZlib, make([]byte, udifSector)); err == nil {
		t.Fatal("udifDecode accepted zlib chunk with bad Adler-32 checksum")
	}
	badZlibDMG := buildSyntheticUDIF(t, []synthChunk{
		{kind: udifZlib, sector: 0, sectors: 1, payload: badZlib},
	})
	d, err := openUDIF(bytes.NewReader(badZlibDMG), int64(len(badZlibDMG)))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d.ReadAt(make([]byte, udifSector), 0); err == nil {
		t.Fatal("ReadAt accepted zlib chunk with bad checksum")
	}
	if d.cache.bytes != 0 {
		t.Fatalf("corrupt chunk was cached (%d bytes)", d.cache.bytes)
	}

	// Zlib stream producing more uncompressed bytes than declared must fail.
	overlongZlib := compressZlib(t, make([]byte, udifSector+1))
	if err := udifDecode(udifZlib, overlongZlib, make([]byte, udifSector)); err == nil {
		t.Fatal("udifDecode accepted overlong zlib chunk")
	}

	// LZFSE stream producing more uncompressed bytes than declared must fail.
	overlongLZFSE := lzfse.EncodeBuffer(bytes.Repeat([]byte{0x5A}, udifSector+16))
	if err := udifDecode(udifLZFSE, overlongLZFSE, make([]byte, udifSector)); err == nil {
		t.Fatal("udifDecode accepted overlong LZFSE chunk")
	}

	// Oversized compressed chunk declaration must be rejected before allocation.
	hugeCompressedDMG := buildSyntheticUDIF(t, []synthChunk{
		{kind: udifZlib, sector: 0, sectors: (udifMaxCompressedChunk / udifSector) + 1, payload: compressZlib(t, plain)},
	})
	if _, err := openUDIF(bytes.NewReader(hugeCompressedDMG), int64(len(hugeCompressedDMG))); err == nil {
		t.Fatal("openUDIF accepted oversized compressed chunk")
	}

	// Out-of-bounds file offset must be rejected.
	badOff := uint64(1 << 40)
	oobDMG := buildSyntheticUDIF(t, []synthChunk{
		{kind: udifZlib, sector: 0, sectors: 1, payload: compressZlib(t, plain), offset: &badOff},
	})
	if _, err := openUDIF(bytes.NewReader(oobDMG), int64(len(oobDMG))); err == nil {
		t.Fatal("openUDIF accepted out-of-bounds chunk offset")
	}
}

func TestAPFSPartitionMalformedGPT(t *testing.T) {
	// Damaged GPT with a 4 GiB entry size must be rejected without attempting to allocate it.
	disk := make([]byte, 8*udifSector)
	copy(disk[udifSector:], "EFI PART")
	binary.LittleEndian.PutUint64(disk[udifSector+72:], 2)
	binary.LittleEndian.PutUint32(disk[udifSector+80:], 4)
	binary.LittleEndian.PutUint32(disk[udifSector+84:], 0xFFFFFFFF)
	if _, _, err := apfsPartition(bytes.NewReader(disk), int64(len(disk))); err == nil {
		t.Fatal("accepted GPT with oversized entry size")
	}

	// Overflowing partition table LBA must fail cleanly.
	binary.LittleEndian.PutUint64(disk[udifSector+72:], math.MaxUint64)
	binary.LittleEndian.PutUint32(disk[udifSector+84:], 128)
	if _, _, err := apfsPartition(bytes.NewReader(disk), int64(len(disk))); err == nil {
		t.Fatal("accepted GPT with overflowing table LBA")
	}

	// Valid GPT with 256-byte entry stride finds the APFS partition at entry 1 using fixed prefix reads.
	disk = make([]byte, 8*udifSector)
	copy(disk[udifSector:], "EFI PART")
	binary.LittleEndian.PutUint64(disk[udifSector+72:], 2)
	binary.LittleEndian.PutUint32(disk[udifSector+80:], 2)
	binary.LittleEndian.PutUint32(disk[udifSector+84:], 256)
	entry1 := 2*udifSector + 256
	copy(disk[entry1:], apfsGUID)
	binary.LittleEndian.PutUint64(disk[entry1+32:], 4)
	binary.LittleEndian.PutUint64(disk[entry1+40:], 7)
	copy(disk[4*udifSector+32:], "NXSB")
	part, n, err := apfsPartition(bytes.NewReader(disk), int64(len(disk)))
	if err != nil {
		t.Fatalf("valid 256-byte stride GPT failed: %v", err)
	}
	if n != 4*udifSector {
		t.Fatalf("size = %d, want %d", n, 4*udifSector)
	}
	m := make([]byte, 4)
	if _, err := part.ReadAt(m, 32); err != nil || string(m) != "NXSB" {
		t.Fatalf("magic = %q, err = %v", m, err)
	}
}
