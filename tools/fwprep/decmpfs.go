// SPDX-License-Identifier: GPL-3.0-or-later

package main

// Files compressed by the file system (decmpfs, "HFS+ compression", which APFS keeps too): the
// file's data fork is empty, its UF_COMPRESSED flag is set, and its contents are in the
// com.apple.decmpfs extended attribute - a 16-byte header (magic "cmpf", the type, the size
// when uncompressed; little-endian) and, for the types that keep it there, the data - or in
// its resource fork, in chunks of 64 KiB each compressed on its own. The types (Apple's
// copyfile.c, AppleFSCompression):
//
//	1, 9   uncompressed, in the attribute       10  uncompressed, in the resource fork
//	3      zlib, in the attribute               4   zlib, in the resource fork
//	7      LZVN, in the attribute               8   LZVN, in the resource fork
//	11     LZFSE, in the attribute              12  LZFSE, in the resource fork
//	13     LZBITMAP, in the attribute           14  LZBITMAP, in the resource fork
//
// A chunk (or the attribute's data) that did not compress is stored whole after a marker
// byte: 0xff (zlib: any byte whose low nibble is 0xf), 0x06 (LZVN), anything but an LZFSE
// block's "b" (LZFSE), 0xff (LZBITMAP). Type 4's fork is a classic resource fork: its header
// gives the data's offset, where a big-endian length, a little-endian chunk count and the
// chunks' (offset, length) pairs (from after the length) are. The other forks start with a
// little-endian table of the chunks' offsets, one more than there are chunks (the last one is
// the fork's end).
//
// LZVN, LZFSE and LZBITMAP are decoded by Apple's reference LZFSE code (lzfse-cgo, BSD/MIT:
// the decoder the UDIF reader uses too).

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"errors"
	"fmt"
	"io"

	"github.com/blacktop/lzfse-cgo"
)

const (
	decmpfsMagic     = 0x636d7066 // "cmpf"
	decmpfsChunk     = 65536
	decmpfsMaxInline = 64 << 20 // an attribute's data, decoded
	decmpfsMaxSize   = 1 << 40
)

// decmpfsHeader is the com.apple.decmpfs attribute's header: type and uncompressed size.
func decmpfsHeader(attr []byte) (kind uint32, size uint64, err error) {
	if len(attr) < 16 || binary.LittleEndian.Uint32(attr) != decmpfsMagic {
		return 0, 0, errors.New("bad com.apple.decmpfs attribute")
	}
	kind, size = binary.LittleEndian.Uint32(attr[4:]), binary.LittleEndian.Uint64(attr[8:])
	if size > decmpfsMaxSize {
		return 0, 0, fmt.Errorf("compressed file of %d bytes", size)
	}
	return kind, size, nil
}

// decmpfsInResource reports whether a type keeps its data in the resource fork.
func decmpfsInResource(kind uint32) bool {
	return kind == 4 || kind == 8 || kind == 10 || kind == 12 || kind == 14
}

// decmpfsBlock decodes one chunk (or the attribute's data) of a type's codec to size bytes.
func decmpfsBlock(kind uint32, data []byte, size int) ([]byte, error) {
	if size == 0 {
		return nil, nil
	}
	if len(data) == 0 {
		return nil, io.ErrUnexpectedEOF
	}
	stored := func() ([]byte, error) {
		if len(data)-1 != size {
			return nil, fmt.Errorf("decmpfs type %d: stored chunk of %d bytes for %d", kind, len(data)-1, size)
		}
		return data[1:], nil
	}
	switch kind {
	case 1, 9, 10:
		if len(data) == size {
			return data, nil
		}
		return stored()
	case 3, 4:
		if data[0]&0x0f == 0x0f {
			return stored()
		}
		zr, err := zlib.NewReader(bytes.NewReader(data))
		if err != nil {
			return nil, fmt.Errorf("decmpfs zlib: %w", err)
		}
		defer zr.Close()
		out := make([]byte, size)
		if _, err := io.ReadFull(zr, out); err != nil {
			return nil, fmt.Errorf("decmpfs zlib: %w", err)
		}
		return out, nil
	case 7, 8:
		if data[0] == 0x06 {
			return stored()
		}
		out := make([]byte, size+1) // room for one more: a longer stream is an error
		if n := lzfse.DecodeLZVNBuffer(data, out); n != uint(size) {
			return nil, fmt.Errorf("decmpfs LZVN: %d bytes for %d", n, size)
		}
		return out[:size], nil
	case 11, 12:
		if data[0] != 'b' {
			return stored()
		}
		out := make([]byte, size+1)
		if n := lzfse.DecodeBufferInto(data, out); n != size {
			return nil, fmt.Errorf("decmpfs LZFSE: %d bytes for %d", n, size)
		}
		return out[:size], nil
	case 13, 14:
		if data[0] == 0xff {
			return stored()
		}
		out := make([]byte, size)
		if status, n := lzfse.LzBitMapDecompressLen(data, out); status != 0 || n != size {
			return nil, fmt.Errorf("decmpfs LZBITMAP: status %d, %d bytes for %d", status, n, size)
		}
		return out, nil
	}
	return nil, fmt.Errorf("decmpfs compression type %d not supported", kind)
}

// decmpfsChunks is where a resource fork's chunks are: offset and length of each.
func decmpfsChunks(kind uint32, rsrc io.ReaderAt, rsrcSize int64, size uint64) ([][2]int64, error) {
	count := int64((size + decmpfsChunk - 1) / decmpfsChunk)
	if count*8 > rsrcSize+8 {
		return nil, errors.New("decmpfs resource fork shorter than its table")
	}
	chunks := make([][2]int64, count)
	if kind == 4 {
		var head [16]byte
		if _, err := rsrc.ReadAt(head[:], 0); err != nil {
			return nil, err
		}
		dataAt := int64(binary.BigEndian.Uint32(head[0:]))
		dataLen := int64(binary.BigEndian.Uint32(head[8:]))
		if dataAt < 16 || dataAt+dataLen > rsrcSize || dataLen < 8+8*count {
			return nil, errors.New("bad zlib resource fork")
		}
		table := make([]byte, 8+8*count)
		if _, err := rsrc.ReadAt(table, dataAt); err != nil {
			return nil, err
		}
		if int64(binary.LittleEndian.Uint32(table[4:])) != count {
			return nil, errors.New("zlib resource fork with the wrong chunk count")
		}
		for i := range chunks {
			off := int64(binary.LittleEndian.Uint32(table[8+8*i:]))
			n := int64(binary.LittleEndian.Uint32(table[12+8*i:]))
			at := dataAt + 4 + off
			if n == 0 || n > 2*decmpfsChunk || at+n > rsrcSize {
				return nil, fmt.Errorf("bad zlib resource chunk %d", i)
			}
			chunks[i] = [2]int64{at, n}
		}
		return chunks, nil
	}
	table := make([]byte, 4*(count+1))
	if _, err := rsrc.ReadAt(table, 0); err != nil && !(err == io.EOF && int64(len(table)) <= rsrcSize) {
		return nil, err
	}
	for i := range chunks {
		start := int64(binary.LittleEndian.Uint32(table[4*i:]))
		end := int64(binary.LittleEndian.Uint32(table[4*i+4:]))
		// LZVN's chunks can be a little larger than what they hold.
		if start < int64(len(table)) || end <= start || end-start > 2*decmpfsChunk || end > rsrcSize {
			return nil, fmt.Errorf("bad resource chunk %d", i)
		}
		chunks[i] = [2]int64{start, end - start}
	}
	return chunks, nil
}

// decmpfsWrite writes a compressed file's contents to w: attr is its com.apple.decmpfs
// attribute, rsrc its resource fork (for the types that keep the data there).
func decmpfsWrite(w io.Writer, attr []byte, rsrc io.ReaderAt, rsrcSize int64) error {
	kind, size, err := decmpfsHeader(attr)
	if err != nil {
		return err
	}
	if !decmpfsInResource(kind) {
		if size > decmpfsMaxInline {
			return fmt.Errorf("decmpfs attribute of %d bytes", size)
		}
		out, err := decmpfsBlock(kind, attr[16:], int(size))
		if err != nil {
			return err
		}
		_, err = w.Write(out)
		return err
	}
	if rsrc == nil {
		return errors.New("compressed file without its resource fork")
	}
	chunks, err := decmpfsChunks(kind, rsrc, rsrcSize, size)
	if err != nil {
		return err
	}
	buf := make([]byte, 2*decmpfsChunk)
	for i, c := range chunks {
		in := buf[:c[1]]
		if _, err := rsrc.ReadAt(in, c[0]); err != nil && !(err == io.EOF && c[0]+c[1] == rsrcSize) {
			return err
		}
		n := int(min(int64(decmpfsChunk), int64(size)-int64(i)*decmpfsChunk))
		out, err := decmpfsBlock(kind, in, n)
		if err != nil {
			return fmt.Errorf("chunk %d: %w", i, err)
		}
		if _, err := w.Write(out); err != nil {
			return err
		}
	}
	return nil
}
