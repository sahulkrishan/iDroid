// SPDX-License-Identifier: GPL-3.0-or-later

package main

// A reader of Apple's UDIF disk images (.dmg), written from the format's public
// descriptions: a 512-byte "koly" trailer points at an XML property list whose blkx
// resources each carry a "mish" table of chunks, every chunk a run of 512-byte sectors
// stored raw, as zeros, or compressed (ADC, zlib, bzip2, LZFSE or LZMA). The image's disk
// is read through it as an io.ReaderAt; a GPT on it gives the APFS partition, which the
// image's APFS reader takes like any other.

import (
	"bytes"
	"compress/bzip2"
	"compress/zlib"
	"container/list"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"sort"
	"sync"

	"github.com/blacktop/go-plist"
	"github.com/blacktop/lzfse-cgo"
	"github.com/ulikunitz/xz"
	"github.com/ulikunitz/xz/lzma"
)

const (
	udifSector   = 512
	udifZero     = 0x00000000
	udifRaw      = 0x00000001
	udifIgnore   = 0x00000002
	udifADC      = 0x80000004
	udifZlib     = 0x80000005
	udifBzip2    = 0x80000006
	udifLZFSE    = 0x80000007
	udifLZMA     = 0x80000008
	udifComment  = 0x7ffffffe
	udifEnd      = 0xffffffff
	udifMishHead = 204
	udifChunkLen = 40

	// Cap a single compressed chunk's encoded and decoded sizes so malformed block
	// tables cannot trigger multi-gigabyte allocations. Raw and zero runs stream
	// directly and are not subject to this cap.
	udifMaxCompressedChunk = 64 << 20
)

type udifChunk struct {
	kind            uint32
	sector, sectors uint64 // on the disk
	offset, length  uint64 // in the file
}

type udifCacheEntry struct {
	key  int
	data []byte
}

// udifCache is a byte-budgeted LRU cache for decompressed UDIF chunks.
type udifCache struct {
	mu       sync.Mutex
	ll       *list.List
	entries  map[int]*list.Element
	bytes    int64
	maxBytes int64
}

func newUDIFCache(maxBytes int64) *udifCache {
	return &udifCache{
		ll:       list.New(),
		entries:  map[int]*list.Element{},
		maxBytes: maxBytes,
	}
}

func (c *udifCache) get(key int) ([]byte, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if el, ok := c.entries[key]; ok {
		c.ll.MoveToFront(el)
		return el.Value.(*udifCacheEntry).data, true
	}
	return nil, false
}

func (c *udifCache) add(key int, data []byte) {
	if c.maxBytes <= 0 || int64(len(data)) > c.maxBytes {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if el, ok := c.entries[key]; ok {
		ent := el.Value.(*udifCacheEntry)
		c.bytes += int64(len(data)) - int64(len(ent.data))
		ent.data = data
		c.ll.MoveToFront(el)
	} else {
		el := c.ll.PushFront(&udifCacheEntry{key: key, data: data})
		c.entries[key] = el
		c.bytes += int64(len(data))
	}
	for c.bytes > c.maxBytes {
		back := c.ll.Back()
		if back == nil {
			break
		}
		ent := c.ll.Remove(back).(*udifCacheEntry)
		delete(c.entries, ent.key)
		c.bytes -= int64(len(ent.data))
	}
}

// Each blkx describes a partition (or the whole disk on an unpartitioned image).
type udifRange struct {
	start, length int64
}

// udif is the disk of a UDIF image. Decompressed chunks are kept in a byte-bounded
// LRU cache: a reader asks for blocks one by one, and many fall in the same chunk.
// Raw and zero runs are served directly without materializing whole runs.
type udif struct {
	src    io.ReaderAt
	chunks []udifChunk // by sector
	ranges []udifRange
	size   int64
	cache  *udifCache
	locks  [64]sync.Mutex // striped locks so chunks decompress once and in parallel
}

// isUDIF reports whether the file ends in a UDIF trailer.
func isUDIF(src io.ReaderAt, size int64) bool {
	if size < udifSector {
		return false
	}
	magic := make([]byte, 4)
	_, err := src.ReadAt(magic, size-udifSector)
	return err == nil && string(magic) == "koly"
}

func openUDIF(src io.ReaderAt, size int64) (*udif, error) {
	if size < udifSector {
		return nil, errors.New("not a UDIF image")
	}
	koly := make([]byte, udifSector)
	if _, err := src.ReadAt(koly, size-udifSector); err != nil {
		return nil, err
	}
	return readUDIF(src, size, koly, nil)
}

func readUDIF(src io.ReaderAt, size int64, koly []byte, check func([]byte) error) (*udif, error) {
	be := binary.BigEndian
	if string(koly[:4]) != "koly" {
		return nil, errors.New("not a UDIF image")
	}
	usize := uint64(size)
	dataFork := be.Uint64(koly[24:])
	xmlOff, xmlLen := be.Uint64(koly[216:]), be.Uint64(koly[224:])
	if xmlLen == 0 || xmlLen > 64<<20 || xmlOff > usize || xmlLen > usize-xmlOff {
		return nil, errors.New("UDIF image without its property list")
	}
	raw := make([]byte, xmlLen)
	if _, err := src.ReadAt(raw, int64(xmlOff)); err != nil {
		return nil, err
	}
	if check != nil {
		if err := check(raw); err != nil {
			return nil, err
		}
	}
	doc := map[string]any{}
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return nil, fmt.Errorf("UDIF property list: %w", err)
	}
	fork, _ := doc["resource-fork"].(map[string]any)
	blkx, _ := fork["blkx"].([]any)
	if len(blkx) == 0 {
		return nil, errors.New("UDIF image without block tables")
	}
	const maxSectors = uint64(math.MaxInt64 / udifSector)
	d := &udif{src: src}
	for _, b := range blkx {
		entry, _ := b.(map[string]any)
		m, _ := entry["Data"].([]byte)
		if len(m) < udifMishHead || string(m[:4]) != "mish" {
			return nil, errors.New("UDIF block table without its mish header")
		}
		first, dataOff := be.Uint64(m[8:]), be.Uint64(m[24:])
		count := be.Uint64(m[16:])
		if first <= maxSectors && count != 0 && count <= maxSectors-first {
			d.ranges = append(d.ranges, udifRange{int64(first * udifSector), int64(count * udifSector)})
		}
		n := uint64(be.Uint32(m[200:]))
		if n > uint64(len(m)-udifMishHead)/udifChunkLen {
			return nil, errors.New("UDIF block table cut short")
		}
		for i := uint64(0); i < n; i++ {
			c := m[udifMishHead+i*udifChunkLen:]
			kind := be.Uint32(c)
			relSector := be.Uint64(c[8:])
			sectors := be.Uint64(c[16:])
			relOff := be.Uint64(c[24:])
			length := be.Uint64(c[32:])
			if kind == udifComment || kind == udifEnd || sectors == 0 {
				continue
			}
			if first > maxSectors || relSector > maxSectors-first {
				return nil, errors.New("UDIF chunk sector out of range")
			}
			sector := first + relSector
			if sectors > maxSectors-sector {
				return nil, errors.New("UDIF chunk size out of range")
			}
			decodedBytes := sectors * udifSector
			var offset uint64
			if kind != udifZero && kind != udifIgnore {
				if dataFork > usize || dataOff > usize-dataFork || relOff > usize-dataFork-dataOff {
					return nil, errors.New("UDIF chunk outside the file")
				}
				offset = dataFork + dataOff + relOff
				if length > usize-offset {
					return nil, errors.New("UDIF chunk outside the file")
				}
				if kind == udifRaw && length < decodedBytes {
					return nil, fmt.Errorf("UDIF raw chunk at sector %d is truncated (%d bytes of %d)", sector, length, decodedBytes)
				}
				if kind != udifRaw && (decodedBytes > udifMaxCompressedChunk || length > udifMaxCompressedChunk) {
					return nil, fmt.Errorf("UDIF compressed chunk at sector %d exceeds size limit", sector)
				}
			}
			ch := udifChunk{
				kind:    kind,
				sector:  sector,
				sectors: sectors,
				offset:  offset,
				length:  length,
			}
			d.chunks = append(d.chunks, ch)
			if end := int64(ch.sector+ch.sectors) * udifSector; end > d.size {
				d.size = end
			}
		}
	}
	sort.Slice(d.chunks, func(i, j int) bool { return d.chunks[i].sector < d.chunks[j].sector })
	for i := 1; i < len(d.chunks); i++ {
		if d.chunks[i].sector < d.chunks[i-1].sector+d.chunks[i-1].sectors {
			return nil, errors.New("UDIF chunks overlap")
		}
	}
	budget := int64(min(max(workers, 1)*8+32, 128)) << 20
	d.cache = newUDIFCache(budget)
	return d, nil
}

func (d *udif) Size() int64 { return d.size }

func (d *udif) ReadAt(p []byte, off int64) (int, error) {
	if off < 0 {
		return 0, errors.New("UDIF read at negative offset")
	}
	n := 0
	for n < len(p) {
		pos := off + int64(n)
		if pos >= d.size {
			return n, io.EOF
		}
		sector := uint64(pos / udifSector)
		i := sort.Search(len(d.chunks), func(i int) bool { return d.chunks[i].sector+d.chunks[i].sectors > sector })
		if i == len(d.chunks) || d.chunks[i].sector > sector {
			// A hole between chunks reads as zeros, as an unwritten disk does.
			end := d.size
			if i < len(d.chunks) {
				end = int64(d.chunks[i].sector) * udifSector
			}
			k := int(min(int64(len(p)-n), end-pos))
			clear(p[n : n+k])
			n += k
			continue
		}
		c := d.chunks[i]
		start := int64(c.sector) * udifSector
		end := int64(c.sector+c.sectors) * udifSector
		from := pos - start
		k := int(min(int64(len(p)-n), end-pos))
		switch c.kind {
		case udifZero, udifIgnore:
			clear(p[n : n+k])
			n += k
			continue
		case udifRaw:
			rn, err := d.src.ReadAt(p[n:n+k], int64(c.offset)+from)
			n += rn
			if rn < k {
				if err == nil || err == io.EOF {
					err = io.ErrUnexpectedEOF
				}
				return n, fmt.Errorf("UDIF chunk at sector %d: %w", c.sector, err)
			}
			if err != nil && err != io.EOF {
				return n, fmt.Errorf("UDIF chunk at sector %d: %w", c.sector, err)
			}
			continue
		}
		data, err := d.chunk(i)
		if err != nil {
			return n, err
		}
		n += copy(p[n:], data[from:])
	}
	return n, nil
}

func (d *udif) chunk(i int) ([]byte, error) {
	if b, ok := d.cache.get(i); ok {
		return b, nil
	}
	lock := &d.locks[i%len(d.locks)]
	lock.Lock()
	defer lock.Unlock()
	if b, ok := d.cache.get(i); ok {
		return b, nil
	}
	c := d.chunks[i]
	decodedBytes := c.sectors * udifSector
	if decodedBytes > udifMaxCompressedChunk || c.length > udifMaxCompressedChunk {
		return nil, fmt.Errorf("UDIF chunk at sector %d: exceeds size limit", c.sector)
	}
	in := make([]byte, c.length)
	if rn, err := d.src.ReadAt(in, int64(c.offset)); rn != len(in) || (err != nil && err != io.EOF) {
		if err == nil || err == io.EOF {
			err = io.ErrUnexpectedEOF
		}
		return nil, fmt.Errorf("UDIF chunk at sector %d: %w", c.sector, err)
	}
	// Reserve one extra byte of capacity so LZFSE can detect overlong streams.
	out := make([]byte, decodedBytes, decodedBytes+1)
	if err := udifDecode(c.kind, in, out); err != nil {
		return nil, fmt.Errorf("UDIF chunk at sector %d: %w", c.sector, err)
	}
	d.cache.add(i, out)
	return out, nil
}

func udifDecode(kind uint32, in, out []byte) error {
	var r io.Reader
	switch kind {
	case udifRaw:
		if len(in) < len(out) {
			return fmt.Errorf("raw chunk has %d bytes of %d", len(in), len(out))
		}
		copy(out, in)
		return nil
	case udifADC:
		return adcDecode(in, out)
	case udifLZFSE:
		buf := out
		if cap(out) > len(out) {
			buf = out[:len(out)+1]
		} else {
			buf = make([]byte, len(out)+1)
		}
		if n := lzfse.DecodeBufferInto(in, buf); n != len(out) {
			return fmt.Errorf("LZFSE gave %d bytes of %d", n, len(out))
		}
		if cap(out) <= len(out) {
			copy(out, buf)
		}
		return nil
	case udifZlib:
		z, err := zlib.NewReader(bytes.NewReader(in))
		if err != nil {
			return err
		}
		defer z.Close()
		r = z
	case udifBzip2:
		r = bzip2.NewReader(bytes.NewReader(in))
	case udifLZMA:
		var err error
		if bytes.HasPrefix(in, []byte("\xfd7zXZ\x00")) {
			r, err = xz.NewReader(bytes.NewReader(in))
		} else {
			r, err = lzma.NewReader(bytes.NewReader(in))
		}
		if err != nil {
			return err
		}
	default:
		return fmt.Errorf("unknown chunk type %#x", kind)
	}
	if _, err := io.ReadFull(r, out); err != nil {
		return err
	}
	var extra [1]byte
	if n, err := r.Read(extra[:]); n != 0 || err != io.EOF {
		if err != nil && err != io.EOF {
			return err
		}
		return errors.New("compressed chunk has trailing data")
	}
	return nil
}

// adcDecode undoes Apple Data Compression, an LZ77 of three kinds of op: a literal run
// (high bit set), a long match (0x40 set, 16-bit distance) and a short one (10-bit
// distance).
func adcDecode(in, out []byte) error {
	o, i := 0, 0
	for i < len(in) && o < len(out) {
		b := in[i]
		var length, dist int
		switch {
		case b&0x80 != 0:
			length = int(b&0x7f) + 1
			if i+1+length > len(in) || o+length > len(out) {
				return errors.New("ADC literal past the end")
			}
			copy(out[o:], in[i+1:i+1+length])
			i, o = i+1+length, o+length
			continue
		case b&0x40 != 0:
			if i+2 >= len(in) {
				return errors.New("ADC match cut short")
			}
			length, dist = int(b&0x3f)+4, int(in[i+1])<<8|int(in[i+2])
			i += 3
		default:
			if i+1 >= len(in) {
				return errors.New("ADC match cut short")
			}
			length, dist = int(b>>2&0xf)+3, int(b&3)<<8|int(in[i+1])
			i += 2
		}
		from := o - dist - 1
		if from < 0 || o+length > len(out) {
			return errors.New("ADC match outside the output")
		}
		for k := 0; k < length; k++ { // may overlap its own output
			out[o+k] = out[from+k]
		}
		o += length
	}
	if o != len(out) {
		return fmt.Errorf("ADC gave %d bytes of %d", o, len(out))
	}
	if i != len(in) {
		return errors.New("ADC trailing input")
	}
	return nil
}

// apfsGUID is the APFS partition type as a GPT stores it (the first three fields little-endian).
var apfsGUID = []byte{0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11, 0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac}

// apfsPartition finds the APFS container on a disk: a GPT's APFS partition, or the whole
// disk when it is one container with no partition map. HFS+ disks are not read.
func apfsPartition(disk io.ReaderAt, size int64) (io.ReaderAt, int64, error) {
	isNX := func(off int64) bool {
		m := make([]byte, 4)
		_, err := disk.ReadAt(m, off+32)
		return err == nil && string(m) == "NXSB"
	}
	hdr := make([]byte, 92)
	if _, err := disk.ReadAt(hdr, udifSector); err == nil && string(hdr[:8]) == "EFI PART" {
		le := binary.LittleEndian
		tableLBA := le.Uint64(hdr[72:])
		count := uint64(le.Uint32(hdr[80:]))
		entrySize := uint64(le.Uint32(hdr[84:]))
		if entrySize < 128 || count > 1024 || size < 0 {
			return nil, 0, errors.New("GPT with a malformed partition table")
		}
		usize := uint64(size)
		if tableLBA > usize/udifSector {
			return nil, 0, errors.New("GPT with a malformed partition table")
		}
		tableOff := tableLBA * udifSector
		if count > 0 && entrySize > (usize-tableOff)/count {
			return nil, 0, errors.New("GPT with a malformed partition table")
		}
		var e [48]byte
		for i := uint64(0); i < count; i++ {
			if _, err := disk.ReadAt(e[:], int64(tableOff+i*entrySize)); err != nil {
				return nil, 0, err
			}
			first, last := le.Uint64(e[32:]), le.Uint64(e[40:])
			if !bytes.Equal(e[:16], apfsGUID) || last < first {
				continue
			}
			if first > usize/udifSector || last >= usize/udifSector {
				continue
			}
			off := int64(first * udifSector)
			n := int64((last - first + 1) * udifSector)
			if !isNX(off) {
				continue
			}
			return io.NewSectionReader(disk, off, n), n, nil
		}
		return nil, 0, errors.New("no APFS partition in the disk image (HFS+ images are not read yet)")
	}
	if isNX(0) {
		return disk, size, nil
	}
	return nil, 0, errors.New("neither a GPT nor an APFS container in the disk image")
}
