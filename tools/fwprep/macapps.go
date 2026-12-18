// SPDX-License-Identifier: GPL-3.0-or-later

package main

// Expand drag-install applications into the Mac user's Downloads, without
// mounting a volume, installing a package, or running anything from it.

import (
	"bytes"
	"encoding/binary"
	"encoding/xml"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path"
	"path/filepath"
	"strings"
	"unicode"
	"unicode/utf8"

	apfs "github.com/blacktop/go-apfs"
	"github.com/blacktop/go-apfs/types"
	"golang.org/x/sys/unix"
)

var errNoApps = errors.New("no top-level .app folders in this image")
var errDMGFormat = errors.New("unsupported disk image")

func macAppsCmd(args []string) error {
	if len(args) != 2 {
		return errors.New("usage: fwprep mac-apps HOME NAME.dmg")
	}
	err := unpackMacApps(args[0], args[1])
	if err != nil {
		// Settings localizes errors. No filenames from the image in this protocol.
		code := "invalid"
		switch {
		case errors.Is(err, errDMGFormat):
			code = "unsupported"
		case errors.Is(err, errNoApps):
			code = "empty"
		case errors.Is(err, os.ErrExist):
			code = "exists"
		case errors.Is(err, unix.ENOSPC):
			code = "space"
		}
		fmt.Println("dmg", code)
	}
	return err
}

func dmgName(name string) bool {
	return len(name) > 0 && len(name) <= 255 && name != "." && name != ".." &&
		!strings.ContainsAny(name, "/\\\x00") && utf8.ValidString(name) &&
		!strings.ContainsRune(name, utf8.RuneError) && strings.IndexFunc(name, unicode.IsControl) < 0
}

// Pin Downloads and open each component without following links. Keep the
// staging directory outside the running guest until everything is complete.
func unpackMacApps(home, name string) error {
	if !dmgName(name) || name[0] == '.' || !strings.EqualFold(filepath.Ext(name), ".dmg") {
		return errors.New("expected a .dmg file in Downloads")
	}
	out := name[:len(name)-4]
	if !dmgName(out) {
		return errors.New("invalid destination name")
	}
	const dirFlags = unix.O_RDONLY | unix.O_DIRECTORY | unix.O_NOFOLLOW | unix.O_CLOEXEC
	dir, err := unix.Open(home, dirFlags, 0)
	if err != nil {
		return err
	}
	// One private staging location per Mac. A killed extractor releases
	// the lock even if its deferred cleanup never runs. Lock the parent
	// since publishing the staged directory moves it out of the way.
	defer unix.Close(dir)
	if err := unix.Flock(dir, unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return err
	}
	dir, err = unix.Openat(dir, "root", dirFlags, 0)
	if err != nil {
		return err
	}
	for _, part := range []string{"Users", "darwin", "Downloads"} {
		next, err := unix.Openat(dir, part, dirFlags, 0)
		unix.Close(dir)
		if err != nil {
			return err
		}
		dir = next
	}
	defer unix.Close(dir)
	// Reserved alongside root.new, outside the guest. RemoveAll unlinks
	// symlinks inside interrupted bundles without following their targets.
	stage := filepath.Join(home, "mac-apps.new")
	if err := os.RemoveAll(stage); err != nil {
		return err
	}
	var st unix.Stat_t
	if err := unix.Fstatat(dir, out, &st, unix.AT_SYMLINK_NOFOLLOW); err == nil {
		return os.ErrExist
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	fd, err := unix.Openat(dir, name, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if err != nil {
		return err
	}
	file := os.NewFile(uintptr(fd), name)
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Size() > 4<<30 {
		return errDMGFormat
	}
	q, err := imageQuarantine(fd)
	if err != nil {
		return err
	}

	vol, err := appImage(file, info.Size())
	if err != nil {
		return err
	}
	if err := os.Mkdir(stage, 0700); err != nil {
		return err
	}
	defer os.RemoveAll(stage)
	dest, err := os.OpenRoot(stage)
	if err != nil {
		return err
	}
	defer dest.Close()
	w := appWriter{root: dest, quarantine: q, left: 4 << 30, buf: make([]byte, 128<<10)}
	if err := w.unpack(vol); err != nil {
		return err
	}
	after, err := file.Stat()
	if err != nil {
		return err
	}
	if after.Size() != info.Size() || !after.ModTime().Equal(info.ModTime()) {
		return errors.New("disk image changed during extraction")
	}
	return publishApps(stage, dir, out)
}

// User downloads must be single, local UDIF files. In particular, never
// send a downloaded image through firmware decryption or key discovery.
func appImage(file io.ReaderAt, size int64) (appVolume, error) {
	be := binary.BigEndian
	var trailer [512]byte
	if size < 512 {
		return nil, io.ErrUnexpectedEOF
	}
	if _, err := file.ReadAt(trailer[:], size-512); err != nil {
		return nil, err
	}
	if string(trailer[:4]) != "koly" {
		return nil, errors.New("missing UDIF trailer")
	}
	if be.Uint32(trailer[60:]) > 1 || be.Uint64(trailer[224:]) > 8<<20 {
		return nil, errDMGFormat
	}
	if be.Uint32(trailer[80:]) == 2 { // CRC32 of the stored data fork
		start, n := be.Uint64(trailer[24:]), be.Uint64(trailer[32:])
		if start > uint64(size) || n > uint64(size)-start {
			return nil, errors.New("data fork outside disk image")
		}
		sum := crc32.NewIEEE()
		if _, err := io.CopyN(sum, io.NewSectionReader(file, int64(start), int64(n)), int64(n)); err != nil {
			return nil, err
		}
		if sum.Sum32() != be.Uint32(trailer[88:]) {
			return nil, errors.New("disk image checksum mismatch")
		}
	}
	d, err := readUDIF(file, size, trailer[:], checkAppPlist)
	if err != nil {
		return nil, err
	}
	if d.size > 16<<30 {
		return nil, errDMGFormat
	}
	if part, n, err := apfsPartition(d, d.size); err == nil {
		reader, err := apfs.OpenReader(part, n)
		if err != nil {
			return nil, err
		}
		return apfsApps{reader}, nil
	}
	return hfsCatalog(d)
}

// Only accept bounded XML block tables for user downloads. Check nesting
// before handing the same bytes to the recursive property-list decoder.
func checkAppPlist(raw []byte) error {
	r := xml.NewDecoder(bytes.NewReader(raw))
	depth, count := 0, 0
	for {
		token, err := r.Token()
		if err == io.EOF && depth == 0 && count > 0 {
			return nil
		}
		if err != nil {
			return errDMGFormat
		}
		switch t := token.(type) {
		case xml.StartElement:
			depth++
			count++
			if depth > 32 || count > 50000 || (depth == 1 && (count != 1 || t.Name.Local != "plist")) {
				return errDMGFormat
			}
		case xml.EndElement:
			depth--
		case xml.CharData:
			if depth == 0 && len(bytes.TrimSpace(t)) != 0 {
				return errDMGFormat
			}
		}
	}
}

// The two filesystems share BSD directory types and root directory ID 2.
// Keep all path handling and writes in one place, separate from the
// firmware extractor which is allowed to restore owners and special modes.
type appVolume interface {
	ReadDirID(uint64) ([]apfs.Entry, error)
	open(apfs.Entry) (appFile, error)
}

type appFile struct {
	io.ReaderAt
	size       int64
	executable bool
}

type apfsApps struct{ volumeReader }

func (v apfsApps) open(item apfs.Entry) (appFile, error) {
	if item.Type == uint16(types.DT_LNK) {
		target, err := v.Readlink(item.ID)
		if err != nil {
			return appFile{}, err
		}
		return appFile{strings.NewReader(target), int64(len(target)), false}, nil
	}
	f, err := v.OpenFileID(item.ID)
	if err != nil {
		return appFile{}, err
	}
	if !f.Mode.IsRegular() {
		return appFile{}, errDMGFormat
	}
	return appFile{f, f.Size, f.Mode&0111 != 0}, nil
}

type appWriter struct {
	root       *os.Root
	quarantine []byte
	left       int64
	buf        []byte
	links      []string
	entries    int
	seen       map[uint64]bool
}

// imageQuarantine is shared by Downloads import and Finder attachments. Read
// from the opened image so a pathname replacement cannot change its provenance.
func imageQuarantine(fd int) ([]byte, error) {
	q := make([]byte, 65536)
	n, err := unix.Fgetxattr(fd, quarantineAttr, q)
	if err == noXattr || err == unix.ENOTSUP {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	return q[:n], nil
}

func (w *appWriter) mark(f *os.File) error {
	if w.quarantine == nil {
		return nil
	}
	return unix.Fsetxattr(int(f.Fd()), quarantineAttr, w.quarantine, 0)
}

func (w *appWriter) mkdir(name string) error {
	if name != "." {
		if err := w.root.Mkdir(name, 0755); err != nil {
			return err
		}
	}
	if w.quarantine == nil {
		return nil
	}
	dir, err := w.root.Open(name)
	if err != nil {
		return err
	}
	defer dir.Close()
	return w.mark(dir)
}

func (w *appWriter) unpack(v appVolume) error {
	top, err := v.ReadDirID(types.ROOT_DIR_INO_NUM)
	if err != nil {
		return err
	}
	w.seen = map[uint64]bool{types.ROOT_DIR_INO_NUM: true}
	if err := w.mkdir("."); err != nil {
		return err
	}
	count := 0
	for _, app := range top {
		// A DMG will often also have an absolute link to /Applications.
		// Only the contents of actual, visible application directories qualify.
		if app.Type != uint16(types.DT_DIR) || strings.HasPrefix(app.Name, ".") || !strings.EqualFold(path.Ext(app.Name), ".app") {
			continue
		}
		w.links = nil
		if err := w.write(v, app, app.Name, 0); err != nil {
			return err
		}
		if err := w.checkApp(app.Name); err != nil {
			return err
		}
		count++
	}
	if count == 0 {
		return errNoApps
	}
	return nil
}

func (w *appWriter) checkApp(name string) error {
	// Resolve links only after writing all siblings. os.Root checks every
	// hop, including links to links such as Frameworks/*/Versions/Current.
	app, err := w.root.OpenRoot(name)
	if err != nil {
		return err
	}
	defer app.Close()
	for _, link := range w.links {
		if _, err := app.Stat(strings.TrimPrefix(link, name+"/")); err != nil {
			return fmt.Errorf("%w: invalid application link", errDMGFormat)
		}
	}
	info, err := app.Stat("Contents/Info.plist")
	if err != nil || !info.Mode().IsRegular() || info.Size() == 0 {
		return errors.New("application missing Contents/Info.plist")
	}
	return nil
}

func (w *appWriter) write(v appVolume, item apfs.Entry, name string, depth int) error {
	w.entries++
	if w.entries > 100000 || depth > 64 || len(name) >= 1024 || !dmgName(item.Name) {
		return errDMGFormat
	}
	switch item.Type {
	case uint16(types.DT_DIR):
		if w.seen[item.ID] {
			return errors.New("duplicate directory in disk image")
		}
		w.seen[item.ID] = true
		if err := w.mkdir(name); err != nil {
			return err
		}
		children, err := v.ReadDirID(item.ID)
		if err != nil {
			return err
		}
		for _, child := range children {
			if err := w.write(v, child, name+"/"+child.Name, depth+1); err != nil {
				return err
			}
		}
		return nil
	case uint16(types.DT_REG), uint16(types.DT_LNK):
	default:
		return errDMGFormat
	}
	fork, err := v.open(item)
	if err != nil {
		return err
	}
	if fork.size < 0 || fork.size > w.left {
		return errDMGFormat
	}
	w.left -= fork.size
	if item.Type == uint16(types.DT_LNK) {
		if fork.size == 0 || fork.size > 1023 {
			return errDMGFormat
		}
		target := w.buf[:fork.size]
		if _, err := fork.ReadAt(target, 0); err != nil {
			return err
		}
		if target[0] == '/' || !utf8.Valid(target) {
			return errDMGFormat
		}
		w.links = append(w.links, name)
		return w.root.Symlink(string(target), name)
	}
	perm := os.FileMode(0644)
	if fork.executable {
		perm = 0755
	}
	out, err := w.root.OpenFile(name, os.O_CREATE|os.O_EXCL|os.O_WRONLY, perm)
	if err != nil {
		return err
	}
	if err := w.mark(out); err != nil {
		out.Close()
		return err
	}
	// Hide os.File.ReadFrom to reuse the buffer for every file in a large bundle.
	n, err := io.CopyBuffer(struct{ io.Writer }{out}, io.NewSectionReader(fork, 0, fork.size), w.buf)
	closeErr := out.Close()
	if err != nil {
		return err
	}
	if n != fork.size {
		return io.ErrUnexpectedEOF
	}
	return closeErr
}
